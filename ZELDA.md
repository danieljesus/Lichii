# The `zelda` branch

**Very experimental.** This is a personal branch of [Lichii](https://github.com/zortos293/Lichii), a Nintendo Switch 2 emulator, tuned and tested with one game: *The Legend of Zelda: Ocarina of Time*. It is not an official Lichii release and not a separate project. Everything here that can go upstream is proposed there; this branch is where it is tried first.

If you want Lichii, use [Lichii](https://github.com/zortos293/Lichii). If you want to try these builds, they are under [Releases](https://github.com/danieljesus/Lichii/releases). Other games are not tested here and may run worse than on Lichii.

## What it has that Lichii's `nx2` does not

- **Lichii in Spanish:** menus, settings, dialogs, the in-game menu and the status bar, with the launcher language chosen in Settings › General. This branch's own.
- **Precompiled shaders built from your own play**, prepared in the background and resumable. This is the work of [auz466](https://github.com/auz466) (Lichii #1366, open) on top of [zmckenney](https://github.com/zmckenney)'s precompile series; this branch carries it and keeps it merged with `nx2`.
- **macOS:** changes to how render passes and compute work are issued on MoltenVK (Lichii #2341, #2446, open; #2492 and #2635 are now in `nx2`), and precompiled shader records stamped with the results of the cooperative-matrix self-test. The app uses the MoltenVK that `nx2` ships; precise shader arithmetic that Metal can inline, from this branch, was merged into SPIRV-Cross as KhronosGroup/SPIRV-Cross#2762.
- **GPU thread pinning off by default:** with it on, the emulated CPU's threads share the cores left over, which caused long slowdowns in CPU-heavy scenes (Lichii nx2 issue #3441). A setting saved as turned on is kept. This branch's own.
- **Steam Deck:** a GPU wait that `nx2` added for one game (#2818) is kept only for that game; on the Deck it blocked the GPU back thread in every game.
- **Frame generation:** the optical flow estimator rejects motion matches that do not hold both ways and shows the nearer real frame where the motion is uncertain, which removes its sparkles; the estimator from before is kept as a selectable "classic" type (#2709, open).
- **Higher internal resolutions:** an image whose scaled copy cannot be allocated, or is too large to back, stays at its own size instead of ending the emulator (#2694, open).
- **Stability:** a GPU-thread crash when a shader uses a constant buffer the game never binds (#3426, open), video decoder devices stopped before the GPU goes away, and a GPU wait that no longer holds up a stop (#2687, open).
- **Shaders:** shaders the recompiler cannot translate correctly are skipped instead of crashing (among them #3019, open), and precompiled compute shaders are matched by their real use of local memory.
- **Optimization profiles (PGO)** trained on this branch's code with Ocarina of Time, for Linux and Windows, and a release job that reports when a profile no longer fits the code (#1909, now in `nx2`).
- **Audio:** a stream that loses its device keeps playing, and a stuck renderer can be stopped (#2286, #2392, #2429, open).
- **Hardening of file parsers and services** found by fuzzing and review, about thirty changes (among them #2364, #2371, #2372, #2375, #2379, #2380, #2403, #2580, #3311, open), and CPU-emulation fixes (#2281, #2287, open).

More than 80 changes that started here have been merged into Lichii; they are not listed because they are simply part of Lichii now.

## What it does not have

The branch follows `nx2` one batch behind: each build is merged up to a known `nx2` commit, measured on three machines, and only then released. Build 13 is at `nx2` 4c0e80cc9a (nightly 650) of 10 December 2026, plus #3426 and the current versions of #3311, #3019 and #2403.

## Measured, with Ocarina of Time

Build 13's figures are added here once they have been measured on the published packages.

## Known issues

- Rarely, the game stops on its opening video right after starting. Close the emulator and start again.
- On Linux, with GPU thread pinning turned on, GameMode 1.8 and later undoes the thread layout unless its CPU pinning is turned off; the log explains how.
- On Windows with some AMD GPUs, Ocarina of Time can close after its first few frames (Lichii nx2 issue #3480). A fix is proposed upstream (#3482, open) and is not in this build.
- Super Mario Galaxy flickers on NVIDIA RTX 50 GPUs on Windows, from the menu on (Lichii nx2 issue #3400). Turning the render thread off does not help.
- Frame generation (optical flow): where it is unsure of the motion it repeats a real frame, so some motion, more at low frame rates, can look less smooth. The "Lichii Optical Flow Frame Generation (classic)" type is there as an alternative.

## Thanks

To the Lichii maintainers and contributors, who review and merge what we send, and to auz466 and zmckenney, whose precompiled-shader work this branch is built around.
