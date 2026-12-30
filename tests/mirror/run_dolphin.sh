#!/bin/bash
# Runs each homebrew program in Dolphin (dolphin-emu-nogui, headless, software renderer)
# (as NTSC-U: Dolphin's default region for a DOL is PAL, Orca's is NTSC)
# and keeps its frame dumps (at the XFB's own size, not corrected to the TV's aspect ratio,
# which stretched the GameCube pictures by 10 %): dolphin-frames/NAME/*.png. The other side of the mirror
# (tests/mirror/compare.py): Orca's pictures against Dolphin's, program by program.
# Usage: run_dolphin.sh DOLPHIN_NOGUI HOMEBREW_OUT_DIR SECONDS
set -u
dolphin=$1; dir=$2; seconds=$3
out=$PWD/dolphin-frames
mkdir -p "$out"
skip='network|usbgecko|gdbstub|usbkeyboard|templates|romfont|hwtest_'
for console in gc wii; do
    for f in "$dir/$console"/*; do
        [ -f "$f" ] || continue
        name=$(basename "$f")
        if [ -n "${ONLY:-}" ] && ! echo "$name" | grep -Eq "$ONLY"; then continue; fi
        echo "$name" | grep -Eq "$skip" && continue
        user=$(mktemp -d)
        timeout "$seconds" "$dolphin" -u "$user" -p headless -v "Software Renderer" \
            -C Dolphin.Movie.DumpFrames=True -C Dolphin.Movie.DumpFramesSilent=True \
            -C GFX.Settings.DumpFramesAsImages=True -C GFX.Settings.FrameDumpsResolutionType=2 \
            -C Dolphin.Interface.ConfirmStop=False -C Dolphin.Core.FallbackRegion=1 \
            -C Dolphin.Core.EnableCheats=False -e "$f" > "$out/$console.$name.log" 2>&1
        mkdir -p "$out/$console.$name"
        n=0
        while IFS= read -r png; do mv "$png" "$out/$console.$name/" && n=$((n+1)); done < <(find "$user" -name '*.png')
        echo "$console $name: $n frames from Dolphin"
        [ "$n" -eq 0 ] && tail -n 5 "$out/$console.$name.log"
        rm -rf "$user"
    done
done
