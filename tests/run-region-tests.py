#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests against the installed U8g2 library; no ESP32/serial port needed."""
import os
from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[1]
u8g2 = Path(os.environ.get("U8G2_DIR", Path.home() / "Arduino/libraries/U8g2")) / "src"
core = ["u8g2_setup", "u8g2_hvline", "u8g2_ll_hvline", "u8g2_box", "u8g2_buffer",
        "u8g2_intersection", "u8g2_font", "u8x8_setup", "u8x8_display", "u8x8_cad",
        "u8x8_byte", "u8x8_8x8"]
with tempfile.TemporaryDirectory(prefix="region-tests-") as build:
    objects = []
    flags = ["-g", "-O1", "-pthread", "-ffunction-sections", "-fdata-sections",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
             "-I" + str(u8g2), "-I" + str(repo), "-I" + str(repo / "tests/fakes")]
    sources = [u8g2 / "clib" / (name + ".c") for name in core]
    sources += [u8g2 / "clib/u8g2_fonts.c",
                repo / "src/bsp/ST7305_U8g2.cpp", repo / "src/display/region_renderer.cpp",
                repo / "src/display/clock_overlay.cpp", repo / "src/time_sync/clock.cpp",
                repo / "src/display/display_presenter.cpp", repo / "src/refresh/refresh.cpp",
                repo / "tests/region_renderer_test.cpp"]
    for index, source in enumerate(sources):
        obj = Path(build) / f"{index}.o"
        compiler = ["cc"] if source.suffix == ".c" else ["c++", "-std=c++17"]
        subprocess.run(compiler + flags + ["-c", str(source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    binary = str(Path(build) / "region-tests")
    subprocess.run(["c++", "-pthread", "-no-pie", "-fsanitize=address,undefined", "-Wl,--gc-sections",
                    *objects, "-o", binary], check=True)
    # LeakSanitizer cannot inspect processes in ptrace-based sandboxes. Keep
    # address/undefined-behavior checks active; allow local overrides.
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    subprocess.run([binary], check=True, env=env)
