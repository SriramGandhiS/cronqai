#!/usr/bin/env python3
"""Regression guard against transparent/camouflage click-through traps."""
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parents[2]

config_h = (root / "windows/src/config.h").read_text(encoding="utf-8")
overlay_cpp = (root / "windows/src/overlay.cpp").read_text(encoding="utf-8")
browser_cpp = (root / "windows/src/browser.cpp").read_text(encoding="utf-8")
hotkey_cpp = (root / "windows/src/hotkey.cpp").read_text(encoding="utf-8")
cronq_css = (root / "windows/ui/cronq.css").read_text(encoding="utf-8")

errors = []

if not re.search(r"int\s+appearanceMode\s*=\s*0\s*;", config_h):
    errors.append("AppConfig::appearanceMode must default to 0 (Solid Dark)")

if "DwmExtendFrameIntoClientArea" not in overlay_cpp:
    errors.append("overlay.cpp must use DwmExtendFrameIntoClientArea for clickable transparency")

if "(camo && ghost) ? LWA_COLORKEY : 0" not in overlay_cpp:
    errors.append("overlay.cpp must only allow LWA_COLORKEY when Ghost mode is enabled")

if "theme::SetMode(0);" not in overlay_cpp:
    errors.append("UniversalReset() must restore theme::SetMode(0) so Reset escapes transparent mode")

if "COREWEBVIEW2_COLOR{0, 0, 0, 0}" not in browser_cpp or "BLACK_BRUSH" not in browser_cpp:
    errors.append("browser.cpp must use ARGB(0,0,0,0) + BLACK_BRUSH in camouflage mode")

if "ToggleUsesC()" not in hotkey_cpp or "altShiftC" not in hotkey_cpp:
    errors.append("hotkey.cpp must preserve a reachable Id::Camouflage hotkey when toggle_key=c")

for line in cronq_css.splitlines():
    if 'data-appearance="2"' in line and "display:none" in line.replace(" ", "").lower():
        errors.append(f"cronq.css hides controls in transparent mode: {line.strip()}")

if errors:
    for err in errors:
        print(f"FAIL: {err}")
    sys.exit(1)

print("PASS: transparent click-through guard checks passed")
