# NieR Remastered: instructions for a helper's coding agent

> **للمساعد:** سوي clone للريبو، وگل للايجنت: «اقرأ NieR-AGENTS.md وخلينا نختبر». الاختبار يحتاج نسختك من اللعبة وحزمة الاختبار (zip) من صاحب المشروع. مهام الكود ما تحتاج اللعبة. **إذا عندك موبايل بس:** اقرأ قسم "Only a phone".

You are helping on a team project. Answer your user in their language (Arabic is fine). Keep code, comments and commit messages in English.

## What the project is

- Repo: https://github.com/LuJhOn67/NieR-Remastered (`git clone` it; submodules are only needed for the old DXVK fork, not for your work).
- `engine/` builds `dinput8.dll`, a DirectX 12 renderer that loads into NieR:Automata, finds the game's own D3D11 rendering classes through RTTI, and records the same frame on DX12. Vulkan comes later as a second backend of the same engine, switchable by the user.
- `dxvk-nier/` is no longer being worked on. Do not change it.
- The engine draws most of the frame on DX12 behind a test switch. Visual bugs are still open ("vertex explosions", texture flicker). The game still runs its own D3D11 work alongside.
- The game asks how many pixels of something passed the depth test (occlusion queries). With its own draws left out (`nodraw`) the engine now answers from DX12. Confirmed on one computer: an 8 minute round with `nodraw` on looked normal.
- Particle-count read-back comparison (`Compute vf9` + `CopyResource` / `CopySubresourceRegion`, commit `7b88397`) is in `main`; a 7m13s diagnostic run confirmed all `Compute vf9` reads return zero (`Compute vf34` is never called), so skipping D3D11 compute dispatches under `nodraw` is next.

## Base and branches

- `git fetch` and start from the latest `origin/main`. On 2026-12-26 it has the engine code of the test zip (commit `cee68e3`) plus the occlusion query answers, which the zip does not have.
- Work on your own branch and open a pull request. Never push to `main`.

## Build and test (no game needed)

Needs Windows and Visual Studio 2022 with C++ and CMake.

```bat
cmake -S engine -B engine/build -A x64
cmake --build engine/build --config Release
engine\build\Release\parsers_test.exe
engine\build\Release\dx12_test.exe
```

`engine\build.bat` also works if you have the *Build Tools* edition (it expects that path); its outputs are in `engine\build\`.

- `parsers_test` needs no GPU (it uses WARP, Microsoft's software renderer). CI runs it on every pull request that touches `engine/`.
- `dx12_test` needs a real DX12 adapter.
- Run both **before** you change anything, so you know the starting state.

## Only a phone (no Windows PC)

You cannot test the DirectX 12 engine. You can still help:

1. **Task A** (the Vulkan plan): a web-based coding agent can read the repo, write the document and open a pull request.
2. **Code tasks** through pull requests: GitHub builds the engine and runs `parsers_test` on every pull request that touches `engine/`. A first-time contributor's run waits until the owner approves it. To show a test fails without the change, push the test first, then the fix. `dx12_test` is not run by GitHub, so say so in the pull request.
3. **Optional: try the old Android package.** `NieR-Remastered-v0.2-alpha-Android-emulator.zip` on the [v0.2-alpha release](https://github.com/LuJhOn67/NieR-Remastered/releases/tag/v0.2-alpha), in Winlator, GameHub or similar. Follow its `README.txt`. It is the old DXVK build, **not** the new engine, and was never tried on a phone. It needs your own PC copy of the game, and a Vulkan 1.3 driver (Turnip on Snapdragon). Report as a GitHub issue: phone and chip, emulator and driver versions, settings, frame rate, and what happened.
4. **Optional: try the new test zip on the phone**, in GameNative or a similar app that runs PC games with Proton and FEX. Never tried. The goal is **finding errors, not performance**.
   - You need your own copy of the game. Extract the zip into the game folder.
   - Set the environment variable `WINEDLLOVERRIDES=dinput8=n,b`, or our `dinput8.dll` is ignored.
   - First run: delete `nier_engine\continuous` and `preview`. Does the game start, and does `nier_engine\engine.log` appear?
   - Second run: create `continuous`. Third run: create `preview` too.
   - After each run send `engine.log`, especially lines with `dx12: device`, `FAILED`, `STOPPED`, `REFUSED`, `887A`.
   - A visual bug seen only on the phone may come from the translation layers, not from the engine. Say where you saw it.

## Where things are (`engine/src`)

| File | Job |
|---|---|
| `main`, `game`, `hooks`, `detour` | Load into the game, find its classes, hook their functions |
| `textures`, `buffers`, `dynamic`, `shaders` | Hooks that copy the game's resources to DX12 |
| `dx12` | Our device, resource copies, pipeline states |
| `bindings`, `tables` | What each draw has bound, and the DX12 descriptor tables for it |
| `drawpath`, `draws`, `passes`, `fixedstate` | Record draws, clears, copies and dispatches |
| `frame` | Our graphics queue, one command list per frame, fences, hang report |
| `preview` | The window that shows our DX12 picture |
| `occlusion` | The game's occlusion queries: counted on our draws, compared with D3D11's, answered from DX12 under `nodraw` |
| `texpack`, `dds` | HD texture replacement and DDS reading |
| `log` | `nier_engine\engine.log` |

## Traps in this code

- Callbacks that run when a D3D11 object is destroyed must never wait for the engine's lock (deadlock). Queue the work instead.
- After the GPU device is lost, every fence reads `UINT64_MAX` and looks "finished".
- A hook placed in a vtable slot must call whatever was in the slot before.
- Never block one of the game's threads without a time limit.
- `shortcut:` comments mark known limits. They are decisions, not bugs.

## Rules

1. **Never add game files** to the repo or a pull request: no textures, models, shaders dumped from the game, saves, or parts of the exe.
2. Do not edit the progress images or percentages in `README.md`.
3. Small, focused changes. Follow the style of the code around you.
4. Every logic change gets a test that **fails without it**. Show that it does. Never weaken an existing assert to make it pass.
5. Never start the game yourself: your user plays. Say something "works in game" only if your user saw it, and quote the log.
6. If a task needs a decision (a new dependency, a change of design), stop and ask.

## Testing in the game (most useful right now)

A second computer finds bugs much faster. Your user plays; you set the switches, read the log and write the report.

**Setup**
1. Your user needs their own copy of NieR:Automata on PC (tested on the October 2026 update only) and the test zip from the owner. The zip was built from engine commit `cee68e3`. For rounds with `nodraw`, use a `dinput8.dll` built from `main` (or ask the owner for a newer zip): the old one does not answer occlusion queries.
2. Back up the saves first: `Documents\My Games\NieR_Automata`.
3. Extract the zip into the game folder. Turn off ReShade and overlays.

**Switches:** empty files in `<game folder>\nier_engine\`, read every 10 seconds. Create to turn on, delete to turn off.

| File | Effect |
|---|---|
| `continuous` | The engine draws every frame on DX12 (in the zip) |
| `preview` | With `continuous`: our DX12 picture covers the game's (in the zip) |
| `nodraw` | The game's own D3D11 draws, colour clears and target copies are skipped while our picture is visible; its occlusion queries are answered from DX12 |
| `census` | Once: compare the game's picture with ours and log it. The engine deletes the file |

If the screen goes black or the game freezes: delete `preview` and `nodraw`. If it continues, remove `dinput8.dll`.

**Rounds, one at a time** (copy `nier_engine\engine.log` after each: the next start overwrites it)
1. MSAA **off**, about 10 minutes: fights, cutscenes, menu, pause, area change. Look for "vertex explosions" (stretched shapes), flicker, black buildings or shadows.
2. MSAA **on**, about 10 minutes: black screen? freeze? shadows and edges? (This was broken before; fixed, and confirmed on one computer.)
3. Same spot, 2 minutes without `nodraw`, 2 minutes with it: compare GPU power (watts) and load. The game is capped at 60 fps, so the frame rate alone shows little. With `nodraw`, check that `not drawn by the game` and `not cleared / not copied by the game` in the log are not 0, or the old drawing never stopped.

**In the log**, search for: `STOPPED`, `REFUSED`, `GPU hang`, `FAILED`, `887A` (DirectX device errors), `skipped`, `spike:`.

Lines with `occlusion queries:` come every 10 seconds. Without `nodraw`, "differ" should be small next to "compared" (about 2% on the owner's computer). With `nodraw`, "answered" should be close to "counted". Watch the sun glare: it should not show through walls or blink.

**Report** as a GitHub issue: graphics card and driver, resolution, MSAA on or off, round number, what was seen and when, and the matching log lines. A `nier_engine\hang...` folder contains the game's own shaders: send it to the owner privately, **never** upload it.

## Code tasks, in order

### A. Vulkan backend plan (document only, no code changes)
Write `docs/VULKAN_PLAN.md`:
- every place the engine depends on DirectX 12, file by file;
- the Vulkan equivalent of each, and which are hard;
- where the boundary between "shared engine" and "backend" should go, so a user can switch DX12/Vulkan;
- how the game's DXBC shaders would become SPIR-V: compare the options and their licenses;
- a step order where DX12 keeps working after every step.

Done when every claim about our code names the file it comes from.

### B. Resize the preview window's picture
`preview.cpp` keeps the size of the first picture (see its `shortcut:` comment); after a resolution change, pictures are counted as "other" and not shown. Make it resize the swap chain. The GPU may still be using the old images, so wait for it first.
Done when a `parsers_test` case shows a second size being accepted, and both test programs pass.

### C. Live log (ask the owner before starting)
`log()` in `log.cpp` flushes the file on every line, so it cannot record each frame. Propose a buffered design first. The last lines must still reach the disk when the game hangs or crashes.
Done when the design is approved, implemented and tested.

## Report after each task

What you changed, the commands you ran and their real output, what you did not verify, and what the owner should try in the game.
