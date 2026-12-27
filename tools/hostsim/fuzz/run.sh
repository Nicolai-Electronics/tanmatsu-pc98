#!/bin/sh
# run.sh <tag> <v86|real> <seed> <count> [extra env assignments ...]   - one fuzz process, report in $FZ/<tag>.txt
# W = work tree (default: the tree this script is in), FZ = report directory (default $W/fz),
# FUZZ_BIN = binary (default $W/build-fuzz/fuzz), FUZZ_SAV = V86 machine state (default: stage 1 gameplay)
W=${W:-$(cd "$(dirname "$0")/../../.." && pwd)}
FZ=${FZ:-$W/fz}
HDI="/home/renze/neko/downloads/touhou-lls/Touhou Gensoukyou - Lotus Land Story (Japan) [T-En by xJeePx v1.00].hdi"
BIN=${FUZZ_BIN:-$W/build-fuzz/fuzz}
SAV=${FUZZ_SAV:-/tmp/claude-1000/s/353265190846/scratchpad/hostsim/th04_stage1.sav}
tag=$1; mach=$2; seed=$3; count=$4; shift 4
for a in "$@"; do export "$a"; done
mkdir -p "$FZ"
export GLIBC_TUNABLES=glibc.pthread.rseq=0
export FUZZ_OUT=$FZ/$tag.txt
if [ -z "$FUZZ_ONE" ]; then rm -f "$FUZZ_OUT"; fi
if [ "$mach" = v86 ]; then
    exec "$BIN" --hdd "$HDI" --load-state "$SAV" --frames 2 --no-draw --no-audio --fastfuzz $count --fastfuzz-seed $seed >/dev/null 2>$FZ/$tag.err
else
    exec "$BIN" --hdd "$HDI" --multiple 16 --frames ${FUZZ_FRAMES:-360} --no-draw --no-audio --fastfuzz $count --fastfuzz-seed $seed >/dev/null 2>$FZ/$tag.err
fi
