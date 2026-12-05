# Third-Party Notices

## Historical Baseline — SuperPSX

EmotionPSX originated from a fork of [SuperPSX](https://github.com/frangarcj/superpsx/tree/5880f7ceeabb9c38c9e7f96f4bea68a657cc27e3) (Copyright (c) 2026 Francisco José García García, MIT License) before its subsystems (EE dynarec, direct-to-GS renderer, SPU2 hardware audio/reverb, IOP services, GTE/MDEC assembly kernels, and core hardware modules) were rewritten for native PlayStation 2 execution. The original MIT license notice is preserved here in recognition of that ancestry.

## PS1 GTE Test Vectors (`tests/gte_playground/`)

Copyright (c) 2020 Jakub Czekański under the [MIT license](licenses/ps1-tests-MIT.txt). All 1,150 GTE inputs, opcodes, and expected outputs come from [ps1-tests](https://github.com/JaCzekanski/ps1-tests/blob/f727802fead11f1daa7549285548392ef87749cb/gte/test-all/tests.c).

## OpenBIOS

Copyright (c) 2019 PCSX-Redux authors under the MIT license. Builds read a user-supplied OpenBIOS image and embed it in the game ELF; the tree carries the embedding assembly and an optional memory-card directory-matching patch under the same MIT license. Retain the BIOS image notices (including Shinonome font credits) when redistributing binaries containing OpenBIOS. [OpenBIOS font notices](https://github.com/pcsx-redux/nugget/blob/c51f16e6ca6eb074be9f6a47de9a797da94701d0/openbios/charset/README.md) · [OpenBIOS distribution notices](https://github.com/pcsx-redux/pcsx-redux/blob/e7262118bfb61fe513924070aa7632f4d19e4e76/LICENSES.md) · [Nugget LICENSE](https://github.com/pcsx-redux/nugget/blob/c51f16e6ca6eb074be9f6a47de9a797da94701d0/LICENSE)

## QR Code Generator

Copyright Project Nayuki under the MIT license. Optional QR report builds compile an externally supplied `qrcodegen.c` and header. Retain Project Nayuki's notice and terms when distributing builds that enable QR telemetry. [Project Nayuki license](https://github.com/nayuki/QR-Code-generator/blob/720f62bddb7226106071d4728c292cb1df519ceb/c/qrcodegen.h)

## PS2SDK, Drivers, and Newlib

PS2SDK is primarily under the Academic Free License 2.0, with individual components carrying their own terms ([PS2SDK LICENSE](https://github.com/ps2dev/ps2sdk/blob/37a871c4b1def9489bea6bc16439095fa9edd355/LICENSE)). Retail builds link PS2SDK EE libraries (pad, multitap, fileXio, kernel threads/semaphores) and embed IOP modules (`iomanX`, `fileXio`, `ps2dev9`, `ps2atad`, `ps2hdd`, `ps2fs`, `libsd`, `usbd`, SIO2/PADMAN/multitap; exFAT builds substitute `bdm`, `ata_bd`, and `bdmfs_fatfs` containing ChaN's FatFs). Newlib provides the EE C and math libraries ([newlib notices](licenses/newlib.txt)). Builds emit a `.map` file beside each ELF so every linked archive member can be audited.

## GCC Runtime & Optional LLVM Compiler Builtins

PS2DEV GCC links arithmetic helpers from `libgcc.a` under GPL-3.0-or-later WITH GCC-exception-3.1 ([GCC Runtime Library Exception 3.1](https://www.gnu.org/licenses/gcc-exception-3.1.html)). Optional standalone builds can substitute selected builtins from LLVM compiler-rt 20.1.8 under Apache-2.0 WITH LLVM-exception ([compiler-rt license](licenses/LLVM-compiler-rt.txt)).
