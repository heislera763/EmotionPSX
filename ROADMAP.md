# EmotionPSX Roadmap

EmotionPSX sustains full native PlayStation 1 cadence (`59.826 Hz` NTSC / `49.761 Hz` PAL) with SPU2 hardware 24-voice ADPCM/reverb synthesis and continuous 44.1 kHz CD-DA/XA audio across flagship PS1 titles on physical PlayStation 2 consoles.

## Next Priorities

- **Broad Library Compatibility Sweep:** Exercise and verify the full multi-genre PS1 library on physical SCPH-30001 (racing, 3D action, RPGs, rhythm, streaming open-world, multi-disc) covering rendering, audio fidelity, memory cards, and performance.
- **DualShock / Analog & SPU IRQ9 Accuracy:** Complete SCPH-1200 DualShock analog/rumble controller emulation (*Ape Escape*, *Gran Turismo*) and half-block SPU IRQ9 comparator precision (*Valkyrie Profile*) under hardware-accurate defaults.
- **Cross-Block / Loop JIT & Headroom Expansion:** Retain validated RAM/scratchpad base pointers, alignment proofs, and register allocations across hot loop back-edges to build even more EE headroom on the heaviest 3D scenes and eliminate remaining cold-compile load spikes.
- **VU1 GPU Offload:** Offload PS1 polygon unpacking and GIF packet assembly to the idle VU1 coprocessor (VIF1 + `XGKICK` via GIF Path 1) in parallel with EE CPU execution, with strict Path 1 / Path 3 ordering for VRAM uploads and readbacks.
- **Opt-In PS2 Enhancements (strictly separate from accurate defaults):** Higher internal GS resolution, widescreen geometry, and enhanced video output modes without disturbing guest timing or accurate defaults.
- **Permissively Licensed Releases:** Maintain audited, copyleft-free APA/PFS and exFAT release builds with full component link-map provenance.
