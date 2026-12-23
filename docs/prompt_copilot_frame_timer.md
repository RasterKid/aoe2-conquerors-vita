# Prompt for Copilot — investigate the Age of Empires frame timer on D2Vita

Copy everything below this line into Copilot.

---

## Your task

Find why the Age of Empires (`EMPIRES2.EXE`) guest receives its frame timer about 16
times too slowly on this PS Vita port, and propose one small fix behind an
environment flag. Do not refactor anything.

## Context

This repository is `D2Vita`: an x86-to-ARM dynamic recompiler plus Win32 shims that
runs Windows games on a PS Vita (Cortex-A9, VitaSDK). The guest here is Age of
Empires, run through the same wrapper that was built for Diablo II. The port works
well enough to boot the game, show the menus, load a campaign and reach the map.

Reading order: `AGENTS.md`, then `docs/ghidra_aoe_deepdive.md` (an existing Ghidra
deep dive on `EMPIRES2.EXE`), then the files listed below.

## What the hardware log shows (these are measured facts, not theory)

Run: 240 s, build `0.2.3+7e6d04257233`, log `boot_progress.txt`.

1. At 28 s the guest arms one timer:
   `timer: SetTimer hwnd=0x04200260 id=0x1 periode=50 ms (armes=1)`
2. In game the guest receives `WM_TIMER` (0x113) about 1.2 times per second:
   `pompe: appels=49 vides=6 livres=42 timer=6 paint=0 disp=624 present=64 (5 s)`
   That is 6 timer messages in 5 s, against a requested 20 per second.
3. On the menus the same timer does arrive faster (7–8 per second at 42–43 s).
4. Presented frames follow the timer rate, not a rendering cost:
   `present=47 → 52 → 57 → 64` over 20 s.
5. The machine is idle while this happens:
   `cpu(10s): occupes c0=27..47% c1=0..15% c2=1..4% c3=9% | brut: fenetre=10383738us c0-idle=7477950us`
   So the main guest thread idles about 7 s of every 10 s.
6. Emulator cost over 233 s is small and not the wall:
   `alive: … io=566ms jit=2088ms n=4226 sync=272ms`
7. The guest does block in the pump, about 5 times per second:
   `pompe: GetMessageA attend — file vide, 994 attente(s) depuis le debut`
8. The timer was never suspended: `pompe: minuteur SUSPENDU` appears 0 times in the log.
9. The 4th Vita core is refused by the kernel; three user cores are available.

## Where to look (start here, do not widen without a reason)

- `src/runtime/win32_shims_aoe.cpp`
  - `aoe_timer_due()` — turns an expired `SetTimer` into `WM_TIMER`. Note its own cap:
    at most one synthesized timer per 16 ms. Read the whole comment block.
  - the `SetTimer` shim (8 slots, `periodMs`, `dueMs`).
- `src/runtime/win32_shims_user32_d2.cpp`
  - `PeekMessageA` around the timer push (the `dgArmed` / `dgSuspect` state machine and
    its "one empty answer before a timer goes out" rule).
  - `GetMessageA` around the `for(;;)` block: `pump_drop_stale_click`, the 16 ms input
    tick, `aoe_timer_due`, `lw_peek_empty`, then `g_sched->wait_noresult(nv,1)` when
    `g_realclock` and not `D2_NOPUMPWAIT`.
  - the 5 s `pompe:` counters (`appels`, `vides`, `livres`, `timer`, `disp`, `present`).
- `src/runtime/frame_profile.cpp` — `lw_frame()`, the `rendu:` / `attentes(10s)` lines.
- `tools/rt_boot.cpp` — the `HostOps dd` block that wires `present` and `on_frame`.
- `third_party/winx86/src/runtime/ddraw_emul.cpp` — `present_primary()`: the
  `D2_FRAMEONWRITE` hook, the 16 ms present throttle and the temporary probe line
  `[ddraw] primaire->present #N frameonwrite=… on_frame=…`.

## The questions to answer, in this order

1. Why does a 50 ms timer reach the guest 1.2 times per second in game, but 7–8 times
   per second on the menus? Name the code path that throttles it.
2. While the guest is idle 70% of the time, which wait consumes that time? Give the
   call site and the wait length. Do not answer "the pump" unless you can point at the
   line and at a measured wait duration.
3. Is one frame of guest work cheaper or dearer than the 16 ms present throttle? Say
   what evidence you have.

## Rules

- No changes outside the two shim files and, if strictly needed, `frame_profile.cpp`.
- Any behaviour change goes behind a new environment flag. The shipped default must
  keep today's behaviour exactly.
- Do not change the scheduler, the dynarec emitter or the build system.
- Diablo II must keep its current behaviour. The pump has a `g_guestRunexe` gate for
  exactly this reason: read it before you touch it.
- Reply in short sentences. Distinguish three things clearly: what you read in the
  source, what a log line proves, and what you are guessing.
- Do not invent log lines or hardware results. There is no Vita here.

## What to deliver

1. The call chain from `SetTimer` to `DispatchMessageA`, with file and line numbers.
2. The one or two code sites that cause the 16x shortfall, with the reason.
3. One patch, smallest possible, behind a flag, with the flag name and both values.
4. The exact log lines a Vita run must show to prove the fix works, and the lines that
   would prove it failed.
5. What the change costs in CPU or memory, briefly.
