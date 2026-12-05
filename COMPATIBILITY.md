# Compatibility List

This is a living list of PlayStation (PS1) titles tested on physical PlayStation 2 hardware using EmotionPSX with bundled OpenBIOS, internal HDD storage, and SPU2 hardware audio. Physical hardware testing so far has been conducted on an SCPH-30001; reports from other console revisions are welcome.

| Game | Game ID | Status | Observations |
|---|---|---|---|
| Castlevania: Symphony of the Night (USA) | `SLUS_000.67` | Playable | Runs smoothly in 480p with clean 2D/HUD rendering, semi-transparency, and uninterrupted CD-DA soundtrack playback. |
| Metal Gear Solid (USA) | `SLUS_005.94` / `SLUS_007.76` | Playable | Runs smoothly through the opening dock sequence with hardware SPU2 voices and reverb, clean 3D rendering, and multi-disc swap support via `.m3u` with a shared Disc 1 VMC. |
| Ridge Racer (USA) | `SCUS_943.00` | Playable | Runs smoothly in 480p with clean 3D visuals, uninterrupted CD-DA music, and verified in-game overlay pause/mute/resume. |
| Silent Hill (USA v1.1) | `SLUS_007.07` | Playable | Runs smoothly in 480p across 3D foggy street gameplay with hardware SPU2 reverb and clean audio; brief hitching can occur during heavy scene-load transitions. |
| Tekken 3 (USA) | `SLUS_004.02` | Playable | Runs smoothly in 480p with crisp 3D fights and clean, phase-locked CD-XA music. |
| Tomb Raider (USA v1.6) | `SLUS_001.52` | Playable | Runs smoothly in 480p through 3D Caves gameplay with multi-track (57-track) CD-DA audio and clean visuals. |

## Adding Entries

- Use canonical Sony Game IDs (`XXXX_NNN.NN` from `SYSTEM.CNF`; list Disc 1 first for multi-disc titles).
- Suggested status values: `Playable`, `In-Game` (boots and plays with notable issues), `Menus`, `Bootable`, `Broken`.
- Note console model, output mode (`480p` / `480i`), disc format (`.cue`/`.bin`, `.m3u`), and any visual, audio, save, or disc-swap observations.
