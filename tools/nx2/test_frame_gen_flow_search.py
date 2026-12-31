#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check single levels of Lichii Optical Flow's block search on Vulkan, including lavapipe.

Needs the same tools and Python packages as test_frame_gen_shaders.py.
--shader <file> runs the checks against another version of frame_gen_flow_search.comp.
"""

import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

import numpy as np
from vulkan import VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT

from test_frame_gen_shaders import VulkanTest

W, H = 128, 32


def search(vk, shader, previous, motion, coarse):
    """Offsets point from the current frame to the previous one, in this level's pixels."""
    previous = np.broadcast_to(previous, (H, W)).astype(np.float16)[:, :, None]
    current = np.roll(previous, -motion, axis=1)
    field = np.full((H // 2, W // 2, 2), (coarse / 2, 0), np.float16)
    inputs = [vk.image(np.ascontiguousarray(data), fmt)
              for data, fmt in ((current, VK_FORMAT_R16_SFLOAT), (previous, VK_FORMAT_R16_SFLOAT),
                                (field, VK_FORMAT_R16G16_SFLOAT))]
    output = vk.image(np.zeros((H, W, 2), np.float16), VK_FORMAT_R16G16_SFLOAT)
    # The push constants are integers: size, radius, has_coarse, subpixel, check_reverse.
    constants = struct.unpack("6f", struct.pack("6i", W, H, 1, 1, 0, 0))
    found = vk.dispatch(shader, inputs, output, constants)
    return found[8:-8, 40:-40]


def texture(size):
    """A square of noise without repeats."""
    y, x = np.mgrid[:size, :size].astype(np.uint32)
    return 0.2 + 0.6 * (((x * 73856093 ^ y * 19349663) >> 8) % 1000) / 1000


def coarsest(vk, shader, current, previous, check):
    """The coarsest level's full search, after the reverse search it is checked against."""
    size = len(current)
    newer, older = (vk.image(data.astype(np.float16)[:, :, None], VK_FORMAT_R16_SFLOAT)
                    for data in (current, previous))
    unused, back, output = (vk.image(np.zeros((size, size, 2), np.float16),
                                     VK_FORMAT_R16G16_SFLOAT) for _ in range(3))
    constants = [struct.unpack("6f", struct.pack("6i", size, size, 6, 0, 0, check_reverse))
                 for check_reverse in (0, check)]
    vk.dispatch(shader, [older, newer, unused], back, constants[0])
    return vk.dispatch(shader, [newer, older, back], output, constants[1])


def check_reverse_search(vk, shader):
    # A highlight at the centre changes in place. A patch 5 pixels to the right, the same in both
    # frames, looks like the new highlight, but matches itself in the reverse search.
    previous = texture(32)
    y, x = np.mgrid[-2:3, -2:3]
    glow = 0.3 + 0.1 * ((x * x + y * y) % 5)
    previous[14:19, 19:24] = glow
    current = previous.copy()
    current[14:19, 14:19] = glow
    # The same noise 3 pixels to the left and 2 down.
    moved = np.roll(texture(32), (2, -3), axis=(0, 1))
    # A patch crosses a still background 6 pixels to the right. The way back starts where the patch
    # was, not where it is.
    background = texture(32)
    patch = np.roll(texture(32), (11, 7), axis=(0, 1))[:7, :7]
    patch_older, patch_newer = background.copy(), background.copy()
    patch_older[12:19, 8:15] = patch
    patch_newer[12:19, 14:21] = patch
    patch_centre = (slice(15, 16), slice(17, 18))
    # A picture twice as fine moves 5 of its pixels on both axes, 2.5 of this level's. At this pixel
    # the search finds 2 one way and 3 the other, which is as close as whole pixels get.
    fine = np.kron(texture(16), np.ones((4, 4)))
    half_older, half_newer = (np.roll(fine, step, axis=(0, 1)).reshape(32, 2, 32, 2).mean((1, 3))
                              for step in (0, 5))
    half_pixel = (slice(20, 21), slice(16, 17))
    centre = (slice(16, 17), slice(16, 17))
    inside = (slice(10, -10), slice(10, -10))
    return [
        (name, np.all(coarsest(vk, shader, newer, older, check)[where] == motion, axis=2).mean(),
         motion)
        for name, newer, older, check, where, motion in (
            ("in-place change, one-way search takes the look-alike", current, previous, 0, centre,
             (5, 0)),
            ("in-place change, reverse search rejects it", current, previous, 1, centre, (0, 0)),
            ("true motion survives the reverse search", moved, texture(32), 1, inside, (3, -2)),
            ("a patch's motion is checked where it came from", patch_newer, patch_older, 1,
             patch_centre, (-6, 0)),
            ("a diagonal motion of half a pixel survives", half_newer, half_older, 1, half_pixel,
             (-2, -2)),
        )
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shader", type=Path, default=Path(__file__).resolve().parents[2] /
                        "src/video_core/host_shaders/frame_gen_flow_search.comp")
    args = parser.parse_args()

    random = np.random.default_rng(1)
    noise = random.random((H, W)) * 0.4
    # The same 16 pixel step again and again, each a little different, so a neighbour almost matches.
    steps = np.tile(noise[:, :16], W // 16) + random.random((H, W)) * 0.012
    checks = (
        ("slow steps, coarser level one step off", steps, 1, 16),
        ("still steps, coarser level one step off", steps, 0, 16),
        ("fast motion, coarser level right", noise, 24, 24),
        ("fast motion, coarser level one pixel off", noise, 25, 24),
        ("flat area follows the coarser level", np.full(W, 0.5), 24, 24),
    )
    failed = 0
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "search.spv"
        subprocess.run(["glslangValidator", "-V", str(args.shader), "-o", str(binary)], check=True)
        vk = VulkanTest()
        try:
            for name, previous, motion, coarse in checks:
                found = search(vk, binary, previous, motion, coarse)
                right = np.all(found == (motion, 0), axis=2).mean()
                failed += right != 1
                print(f"{'PASS' if right == 1 else 'FAIL'} {name}: "
                      f"{right:.0%} of the pixels found {motion}")
            for name, right, motion in check_reverse_search(vk, binary):
                failed += right != 1
                print(f"{'PASS' if right == 1 else 'FAIL'} {name}: "
                      f"{right:.0%} of the pixels found {motion}")
        finally:
            vk.close()
    raise SystemExit(1 if failed else 0)


if __name__ == "__main__":
    main()
