# The `zelda` branch

**Very experimental.** This is a personal branch of [Lichii](https://github.com/zortos293/Lichii), a Nintendo Switch 2 emulator, tuned and tested with one game: *The Legend of Zelda: Ocarina of Time*. It is not an official Lichii release and not a separate project. Everything here that can go upstream is proposed there; this branch is where it is tried first.

If you want Lichii, use [Lichii](https://github.com/zortos293/Lichii). If you want to try these builds, they are under [Releases](https://github.com/danieljesus/Lichii/releases). Other games are not tested here and may run worse than on Lichii.

## What it has that Lichii's `nx2` does not

- **Precompiled shaders built from your own play**, prepared in the background and resumable. This is the work of [auz466](https://github.com/auz466) (Lichii #1366, open) on top of [zmckenney](https://github.com/zmckenney)'s precompile series; this branch carries it and keeps it merged with `nx2`.
- **macOS:** a MoltenVK build of our own (cooperative matrices, and precise shader arithmetic that Metal can inline; the latter was merged into SPIRV-Cross as KhronosGroup/SPIRV-Cross#2762), plus several changes to how render passes and compute work are issued on MoltenVK (Lichii #2307, #2310, #2341, #2446, #2492, open; #2635 is now in `nx2`).
- **Steam Deck and other four-core CPUs:** the GPU back thread gets a physical core to itself (#2667, open); host images are reused instead of recreated (#1955, open).
- **Frame generation:** the optical flow estimator rejects motion matches that do not hold both ways and shows the nearer real frame where the motion is uncertain, which removes its sparkles; the estimator from before is kept as a selectable "classic" type (proposed upstream).
- **Higher internal resolutions:** an image whose scaled copy cannot be allocated, or is too large to back, stays at its own size instead of ending the emulator (#2694, open).
- **Stability:** a GPU query-cache race fixed (#2627, now in `nx2`), video decoder devices stopped before the GPU goes away, and a GPU wait that no longer holds up a stop (#2687, open).
- **Optimization profiles (PGO)** trained on this branch's code with Ocarina of Time, for Linux and Windows, and a release job that reports when a profile no longer fits the code (#1909, open).
- **Audio:** a stream that loses its device keeps playing, and a stuck renderer can be stopped (#2286, #2392, #2429, open).
- **Hardening of file parsers and services** found by fuzzing and review, about thirty changes (among them #2364, #2371, #2372, #2375, #2379, #2380, #2403, #2496, #2580, open), and CPU-emulation fixes (#2264, #2266, #2281, #2287, open).

More than 80 changes that started here have been merged into Lichii; they are not listed because they are simply part of Lichii now.

## What it does not have

The branch follows `nx2` one batch behind: each build is merged up to a known `nx2` commit, measured on three machines, and only then released. Build 11 is at `nx2` f1b8c354a4 of 29 November 2026, plus #2611.

## Measured, with Ocarina of Time

Build 11's figures are added here once they have been measured on the published packages.

## Known issues

- Rarely, the game stops on its opening video right after starting. Close the emulator and start again.
- On Linux, GameMode 1.8 and later undoes the four-core thread layout unless its CPU pinning is turned off; the log explains how.
- Frame generation (optical flow): where it is unsure of the motion it repeats a real frame, so some motion, more at low frame rates, can look less smooth. The "Lichii Optical Flow Frame Generation (classic)" type is there as an alternative.

## Thanks

To the Lichii maintainers and contributors, who review and merge what we send, and to auz466 and zmckenney, whose precompiled-shader work this branch is built around.
