#!/bin/bash
# Builds the open-source homebrew used to check Orca (inside the devkitpro/devkitppc
# image): devkitPro's GameCube and Wii examples and Dolphin's hardware tests (pointed
# at Orca's debug port by patch_hwtests.py). Output: homebrew-out/{gc,wii}/*.dol|elf
# and homebrew-out/sources.txt (the commit of each repository).
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=$PWD/homebrew-out
mkdir -p "$out/gc" "$out/wii" src
: > "$out/sources.txt"
: > "$out/build.log"
clone() { # url dir
    git clone -q --depth 1 --recursive "$1" "src/$2" && echo "$2 $(git -C "src/$2" rev-parse HEAD) $1" >> "$out/sources.txt"
}
clone https://github.com/devkitPro/gamecube-examples gamecube-examples
clone https://github.com/devkitPro/wii-examples wii-examples
clone https://github.com/dolphin-emu/hwtests hwtests

# examples: every directory with a Makefile and a source folder is one program
build_examples() { # repo console
    find "src/$1" -name Makefile -printf '%h\n' | sort | while read -r d; do
        [ -d "$d/source" ] || continue
        name=$(echo "${d#src/$1/}" | tr '/' '_')
        if make -C "$d" >> "$out/build.log" 2>&1; then
            dol=$(ls "$d"/*.dol 2>/dev/null | head -1)
            if [ -n "$dol" ]; then cp "$dol" "$out/$2/$name.dol"; echo "built $2/$name"; else echo "no dol: $2/$name"; fi
        else
            echo "build failed: $2/$name"
        fi
    done
}
build_examples gamecube-examples gc
build_examples wii-examples wii

# Dolphin's hardware tests (Wii programs)
if python3 "$here/patch_hwtests.py" src/hwtests >> "$out/build.log" 2>&1; then
    (cd src/hwtests && mkdir -p build && cd build &&
     cmake -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_TOOLCHAIN_FILE=../toolchain-powerpc.cmake -G Ninja .. &&
     ninja -k 0) >> "$out/build.log" 2>&1 || echo "hwtests: some did not build"
    for f in src/hwtests/build/*/*.elf; do
        [ -f "$f" ] && cp "$f" "$out/wii/hwtest_$(basename "$f")" && echo "built wii/hwtest_$(basename "$f")"
    done
else
    echo "hwtests: patch failed"
fi
ls -la "$out/gc" "$out/wii"
