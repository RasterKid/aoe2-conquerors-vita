# AGENTS.md — D2Vita (PS Vita Porting Project)

## Project Overview
This repository implements `D2Vita`, an x86-to-ARM dynamic recompilation / binary translation wrapper for running Win32 x86 titles—originally *Diablo II* and now *Age of Empires II - The Age of Kings* (`EMPIRES2.EXE` and related modules)—on the PlayStation Vita.

- **Target Hardware:** PlayStation Vita (ARMv7 Cortex-A9 NEON, VitaSDK / HENkaku runtime environment).
- **Host / Build Environment:** WSL Ubuntu on Linux/Windows with `VitaSDK` toolchain (`arm-vita-eabi-*`), Java JDK, CMake/Make build scripts, and **Ghidra** installed—including an **already-analyzed Age of Empires: The Age of Kings project** in WSL.
- **Guest Target:** Win32 x86 *Age of Empires* (`EMPIRES2.EXE` at `ux0:data/AOE2/`, `INTERFAC.DRS` at `ux0:\data\AOE2\DATA\INTERFAC.DRS`, fonts at `ux0:\data\AOE2\SYSTEM\FONTS\`, AVIs under `ux0:data/AOE2/avi/`, MIDI tracks under `ux0:data/AOE2/sound/`), alongside *Diablo II* / Win32 API stubs, guest threads, and arena/JIT memory model.

---

## Available Reverse-Engineering & Tooling Environment
- **Ghidra + Java JDK in WSL Ubuntu:** Use the existing Ghidra installation and Java JDK in WSL Ubuntu—and inspect the pre-analyzed *Age of Empires* project first—to verify `EMPIRES2.EXE` functions, UI/cursor rendering routines, font/GDI calls, and data structures rather than guessing blindly.
- **VitaSDK in WSL Ubuntu:** Build and verify Vita binaries/modules using the installed VitaSDK toolchain (`arm-vita-eabi-*`) and existing build scripts.

---

## Core Architecture & Memory Model
1. **Arena & Virtual Memory:**
  - Guest address space is managed inside a defined arena (`membase`, `span`, and a trap region `trap_base..trap_hi`).
  - Out-of-arena memory accesses or writes landing outside the valid arena span (`C3: acces hors arene write`) indicate pointer/allocation/stack/relocation bugs and must be investigated rather than silently ignored.
2. **JIT / Code Cache & Pools:**
  - Translated ARM blocks and RW/RX pools (`piscine RW`, JIT segments) are allocated via Vita memory APIs (`sceKernel*` / `mmap`).
  - Watch for VA fragmentation or `sce` allocation errors (such as `0x80024b0b`) when requesting large contiguous or aligned JIT segments even when free user/cdram/phycont memory appears available.
3. **Scheduler, Threads, Media & Win32/GDI/MCI Stubs:**
  - Guest threads are driven by the scheduler (`scheduler.run()`) and mapped to Vita threads/contexts with `KERNEL32.dll`, GDI, VFW/AVI, cursor, and MCI compatibility stubs.
  - Display palette handling (`D2_PAL_HOLD` / GDI fallback) reaches the `800x600` menu/UI state after `640x480` startup; media, fonts, MIDI audio, and custom cursor blitting/overlays must align with the guest's actual behavior in `EMPIRES2.EXE`.

---

## Current Debugging Priorities (*Age of Empires* / `boot_progress_5.txt` & Core Runtime)
- **AVI Video Playback (`IV41` Unsupported):** Resolve `logo1.avi`, `logo2.avi`, and `intro.avi` failing with `codec IV41 NON gere (seul Indeo 3 l'est)` and stopping at `0 ms` (add `IV41` / Indeo 4 decode support or clean fallback).
- **MIDI Background Music (`MCI_OPEN` Unsupported Sequencer):** Wire an MCI sequencer / MIDI synth backend into `MCI_OPEN` / `MCI_PLAY` / `MCI_STOP` / `MCI_CLOSE` (including `type=""` sequencer requests) feeding `vita-bgm` (22050 Hz stereo), and verify `ux0:data/AOE2/sound/music*.mid` path resolution (including `music10.mid` cache misses).
- **Button Labels & Font Path (`ux0:\data\AOE2\SYSTEM\FONTS\`):** Ensure `pathcache` and file-open hooks normalize `ux0:\data\AOE2\SYSTEM\FONTS\` (`\`/`/` and case), load/register available fonts, map requested Windows font faces (such as `"Copperplate Gothic Light"`) with a fallback font, and use the pre-analyzed Ghidra *Age of Empires* project plus GDI text logs (`CreateFont*`, `TextOutA`, `ExtTextOutA`, `DrawTextA`, text color/palette index) to get visible button text on `800x600` screens.
- **Age of Empires Cursor (`INTERFAC.DRS` & `SetCursor(0x00000000)`):** Use the pre-analyzed Ghidra *Age of Empires* project to trace cursor loading/rendering around `INTERFAC.DRS`, `LoadCursorA`, `curseur: overlay actif`, and `SetCursor(0x00000000)`, then composite or sync the cursor on the displayed `640x480` / `800x600` frame.
- **Core Runtime Stability:** Continue capturing full guest register state (`EIP`, `ESP`, `EAX`–`EDX`) on thread aborts (`MORT d'un fil invite` / `NOBLOCK/ABORT`), investigating trap/bad branches (`0x00000000`, `0x068ffff0`, `0x0054302c`), eliminating out-of-arena writes, and keeping `arenefail` at `0`.

---

## Working Rules for the Agent
- **Check existing WSL tools and the AoE Ghidra project first:** Do not claim Ghidra, Java JDK, VitaSDK, or the analyzed *Age of Empires* Ghidra project are missing or unavailable in WSL Ubuntu—inspect them directly when investigating `EMPIRES2.EXE` or building for Vita.
- **Keep changes minimal, modular, and easy to revert:** Isolate diagnostic logging, media/MIDI/font/cursor hooks, and memory/JIT fixes behind clear flags or helper functions so experiments are easy to toggle and inspect on hardware.
- **Preserve VitaSDK & C/C++ portability:** Ensure all code compiles cleanly with the active VitaSDK toolchain without introducing desktop-only headers or breaking existing build targets.
- **Never fabricate runtime logs or hardware results:** Clearly distinguish between Ghidra static analysis, build checks, and actual PS Vita log output (`boot*.log`, `boot_progress*.txt`, `stage*.txt`, `trace*.txt`, `wx86_progress*.txt`).
- **Explain trade-offs clearly:** When proposing changes to memory pools, cache eviction, dynarec codegen, MIDI synthesis, font loading, or stub behavior, briefly note any impact on performance, memory headroom, or stability.
- **Ask before destructive or wide refactors:** Do not rewrite core scheduler, dynarec emitter, or build system files wholesale without confirming first.

---

## Build & Verification Checklist
1. Check `CMakeLists.txt` / `Makefile` and existing build scripts in the repo before running build commands.
2. Build with the WSL VitaSDK toolchain and confirm zero compiler errors (and note any new warnings).
3. Verify that any new log lines include enough context (PC/EIP, address, size, path, codec/MCI code, error code) to trace failures from a Vita log dump.