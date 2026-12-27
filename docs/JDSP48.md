# JDSP48 audio for Super Mario Galaxy 2

Use the Sound page to select Speakers, Audio Quality and Low Latency Audio. Restart the game to apply changes. Volume remains live. The active mode appears in the in-game Sound page. The two new preferences are independent. Stock Switch uses Hagi and SDL. Its low-latency option lowers the host drain target from two device periods to one. The guest still has internal buffering.

On supported Windows endpoints each Wii mode keeps the guest decoder, pitch clock, filters, sends, buses and master saturation. A fractional-delay table replaces the two supported voice interpolation operations before their existing filters. A continuous polyphase 3:2 FIR converts the final 80-frame mix to 120 frames at 48 kHz. A stereo selection requests the guest's stereo mode before initialization. With surround, the front buses arrive in right/left order and the rear pair is separate. The host writes FL, FR, zero, zero, SL, SR. There is no bass synthesis, equalizer or limiter.

## Profiles

The Sound menu stores the requested profile independently from low_latency_audio. The running game snapshots both at startup. The active heading reports the current route, including compatibility fallback. On Windows the enhanced path requires a compatible device and the verified 1.4.0 hooks. Other systems retain their existing backend.

| Menu | audio_quality | Voice table |
| --- | --- | --- |
| Stock Switch | stock | Guest interpolation and Hagi output |
| Wii Classic+ | jdsp48_hq | Original enhanced table, also the default for missing or invalid values |
| Wii HQ | wii_hq | Neutral for identified music, Character otherwise |
| Wii Clarity | wii_clarity | Selective for every voice |

The independent Neutral design uses windowed sinc with a Kaiser window and pitch-dependent cutoff. Character interpolates between the Classic+ and Neutral coefficients using a fixed weight of about 0.137. Selective projects a frequency-dependent weighting of the same two responses onto 32 taps. These weights were estimated offline from energy-normalized stream and sample spectra. No program material is stored in the filters. Each table uses 19 banks of 512 mirrored phases and 32 float taps. The three extra read-only tables occupy 3,735,552 bytes. The mixer reads one table per voice with the existing adjacent-bank blend. There is no second mix or additional queue.

### Wii HQ recognition limits

The PCM path is treated as streamed music. This was checked against both channels of a prologue stream. It is a format heuristic, so other PCM content can also receive Neutral. For AFC voices, music_ids.inc contains sorted FNV-1a identifiers for the first 24 decoded sample values starting at the first nonzero sample. The catalogue covers the stereo title pair, the stereo Power Star fanfare and 106 candidate instrument attacks derived from sequence and bank references. Overlapping effects references were excluded conservatively. Only identifiers and route numbers are stored. The star continuation uses the same table as the playing fanfare.

Only silent starts can defer a decision. A short attack, an unrecognized source or an uncertain AFC entry uses Character. A restart or a gap in the guest tick sequence invalidates the slot decision. Pitch modulation and continuous loops keep it. There is no lookup by RAM address or filename. This cannot identify all music. Shared attacks, modified banks and unusual stream uses can give unexpected assignments. When updating this catalogue, check all available wave starts for conflicting prefixes and replay voice reuse, late entries and the complete star pair.

## Ownership and timing

The generated code contains calls into the runtime. Only the exact SMG2 1.4.0 identity in tools/patches.py receives them. A mismatched instruction stops generation. The patch table participates in GAMELIB_ID. Rebuild the generator and regenerate game libraries after changing the patch table.

The guest owns voice state. One producer publishes complete FIR output with a monotonic frame count. A single event-driven IAudioClient3 consumer uses the negotiated shared period and current padding. The ring bounds bursts at 8192 frames. Its capacity is independent of the requested lead. The consumer never executes guest code. All Wii profiles use the same demand-controlled single-tick DMA and scene schedule, in whole 120-frame units. Low latency requests only the missing frames; standard buffering adds two negotiated periods of reserve, without changing the DSP or switching to the seven-subframe guest schedule. No controller code is changed.

The parallel AudioOut worker acknowledges complete submitted descriptors against delivered frames. It never sets the size of the endpoint request. For WebM, the video decoder lifetime selects the complete original guest movie mix via AudioOut/SDL. SMG2 already dispatches audio after scene updates. No SMG1 scene reorder or THP callback addresses are installed. The direct path keeps its clock but is muted during movie playback and the bounded SDL tail drain. The shadow frame origin is rebased to delivered direct frames on return, rather than counting movie descriptors as direct output. Other AudioOut streams continue through SDL. Movie transitions and endpoint changes require in-game verification. Device errors log the compatibility path. Restart after changing devices for a fresh format negotiation and full stock timing if desired.

## Provenance and limits

The Classic+ table is an independently designed 32-tap fractional-delay filter targeting a measured phase-averaged magnitude response. It uses 1024 phases, mirrored storage and 19 pitch banks. The input history introduces about 14 source samples of delay relative to the original interpolation. The output FIR adds 36 input frames (1.125 ms). Neither number is an end-to-end measurement. The stereo FIR uses the same taps and arithmetic order. No Nebula source, Nintendo assets, generated guest functions or recorded samples are included.

The direct path targets Windows shared float32 at 48 kHz, stereo or six channels with a recognized speaker mask, and periods of 64 to 1024 frames. Other platforms use the existing backend. The native speaker query fix is independent of these preferences. Hardware and gameplay test coverage is documented in the review bundle. No assertion of physical latency parity is made.

For optional aggregate diagnostics set LARECOMP_JDSP_STATS=1 for a test process. Inspect the session log at exit for device cadence, render times, model estimates, gaps, channel peaks before volume, guard failures and fallback messages. No raw samples are written by this option. Timing histograms have a bounded final bucket. A nonzero count there limits percentile precision. Scripted inputs, muting, diagnostic fixtures and hardware measurements are separate from regular playback.
