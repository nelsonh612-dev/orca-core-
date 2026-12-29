#!/bin/bash
# Runs every program built by build_homebrew.sh through tools/orca_homebrew and
# writes a summary (homebrew-report/summary.md, and the job summary on GitHub).
# Usage: run_homebrew.sh ORCA_HOMEBREW_BINARY HOMEBREW_OUT_DIR SECONDS
set -u
tool=$1; dir=$2; seconds=$3
rep=$PWD/homebrew-report
mkdir -p "$rep/pictures"
sum=$rep/summary.md
echo "| program | console | result | notes |" > "$sum"
echo "|---|---|---|---|" >> "$sum"
ok=0; bad=0
# programs that need a network, a USB Gecko, a keyboard or a debugger to do anything
skip='network|usbgecko|gdbstub|usbkeyboard|templates|romfont'
for console in gc wii; do
    for f in "$dir/$console"/*; do
        [ -f "$f" ] || continue
        name=$(basename "$f")
        # ONLY (a regular expression): just those programs (a quicker run while debugging one)
        if [ -n "${ONLY:-}" ] && ! echo "$name" | grep -Eq "$ONLY"; then continue; fi
        if echo "$name" | grep -Eq "$skip"; then echo "| $name | $console | skipped | needs other hardware (romfont: the IPL ROM, a dump of the console) |" >> "$sum"; continue; fi
        flags=""; s=$seconds; modes="sw,gles,apk"
        [ "$console" = wii ] && flags="--wii"
        # Dolphin's hardware tests: exact results, so the JIT without the speed options
        case "$name" in hwtest_*) s=120; modes="sw,gles"; flags="$flags --precise" ;; esac
        # gxtest/tev goes through every TEV combination (hours): a part of it, with the software
        # renderer only (each combination is a new GLES program: Mesa's llvmpipe compiles each)
        case "$name" in hwtest_gxtest_tev*) s=20; modes="sw" ;; esac
        log="$rep/$name.txt"
        timeout 1200 "$tool" $flags --seconds="$s" --modes="$modes" --out="$rep/pictures" "$f" > "$log" 2>&1
        code=$?
        [ $code -eq 124 ] && echo "   (stopped by the 1200 s time limit)" >> "$log"
        # the whole report is in homebrew-report/; here its first lines and the totals
        head -n 60 "$log"
        [ "$(wc -l < "$log")" -gt 60 ] && { echo "   ... ($(wc -l < "$log") lines in all)"; grep -E "program output|tests passed out of|All tests passed|result:" "$log" | tail -n 8; }
        notes=$(grep -E "stop:|gles vs sw|shown vs RAM|tests passed|All tests passed|could not start" "$log" | sed 's/^ *//' | tr '\n' ';' | sed 's/|/\//g' | cut -c1-400)
        if [ $code -eq 0 ]; then ok=$((ok+1)); r=ok; else bad=$((bad+1)); r="FAILED ($code)"; fi
        echo "| $name | $console | $r | $notes |" >> "$sum"
    done
done
echo "" >> "$sum"
echo "**$ok ok, $bad failed**" >> "$sum"
[ -n "${GITHUB_STEP_SUMMARY:-}" ] && cat "$sum" >> "$GITHUB_STEP_SUMMARY"
echo "== $ok ok, $bad failed"
