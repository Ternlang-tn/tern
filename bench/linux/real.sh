#!/usr/bin/env bash
# The Tern / Go / Rust comparisons on a real Linux machine (x86_64 or arm64), not Docker
# Desktop's VM: compute (bench/run.tn), split and regex (bench/std/run.tn strings regex), and
# big maps (bench/maps). One command, from a checkout copied to the machine:
#
#   bash bench/linux/real.sh                 env: RUNS (5)
#
# Needs clang (or gcc as cc), Go 1.25+, Rust (cargo) and GNU time (/usr/bin/time); prints how to
# get whichever is missing. bin/tern is built from bootstrap/ternc.c. The results land in
# bench/linux/out/real-<arch>-<date>.md (and on the terminal as they come).
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD

missing=0
need() { command -v "$1" >/dev/null 2>&1 || { echo "missing: $1    ($2)"; missing=1; }; }
need clang "Debian/Ubuntu: sudo apt install clang; Fedora: sudo dnf install clang"
need go "https://go.dev/dl, 1.25 or newer"
need cargo "curl https://sh.rustup.rs -sSf | sh"
[ -x /usr/bin/time ] || { echo "missing: /usr/bin/time    (sudo apt install time)"; missing=1; }
[ "$missing" = 0 ] || exit 1

echo "== building bin/tern (from bootstrap/ternc.c if the copied one doesn't run here)"
rm -f bin/tern.new
./install.sh "$(mktemp -d)" >/dev/null       # (the argument is only where it puts a link to bin/tern)
export PATH="$root/bin:$PATH"

echo "== fetching the Rust crates and Go modules (the benchmark runners build offline)"
for d in bench/rust bench/std/rust bench/maps/rust; do (cd "$d" && cargo fetch -q); done
for d in bench/go bench/std/go; do (cd "$d" && go mod download); done

mkdir -p bench/linux/out
out="bench/linux/out/real-$(uname -m)-$(date +%Y%m%d-%H%M).md"
{
    echo "# Tern vs Go vs Rust on $(uname -m) Linux ($(date -u +%Y-%m-%dT%H:%MZ))"
    echo
    echo "- CPU: $( (lscpu 2>/dev/null | sed -n 's/^Model name: *//p' | head -1) || echo unknown), $(nproc) cores"
    echo "- kernel $(uname -r); $(go version); $(rustc --version); $(clang --version | head -1)"
    echo "- tern: $(git rev-parse --short HEAD 2>/dev/null || echo 'not a git checkout')"
    echo "- load average at the start: $(cut -d' ' -f1-3 /proc/loadavg)"
    echo
} | tee "$out"

run() {     # a heading, then the command's output, into the results file
    echo "## $1" | tee -a "$out"
    echo | tee -a "$out"
    shift
    "$@" 2>&1 | tee -a "$out" || echo "(failed: $*)" | tee -a "$out"     # (the other sections still run)
    echo | tee -a "$out"
}

run "compute (bench/run.tn)" bin/tern run bench/run.tn -- tasks fib nbody sieve trees words lines intmap sort json
run "split and regex (bench/std/run.tn)" bin/tern run bench/std/run.tn -- strings regex

# big maps: each shape in Tern and Rust + foldhash, best of 3 (wall seconds, peak RSS)
(cd bench/maps/rust && cargo build --release -q)
bin/tern build bench/maps/maps.tn -o bench/maps/maps_tern
{
    echo "## big maps (bench/maps, 2M entries; best of 3)"
    echo
    echo "| shape | Tern s | Tern MB | Rust + foldhash s | Rust MB |"
    echo "|---|---|---|---|---|"
    for mode in si is ss ip; do
        row="| $mode"
        for b in bench/maps/maps_tern bench/maps/rust/target/release/maps; do
            best_s=999; best_kb=0
            for i in 1 2 3; do
                /usr/bin/time -v "$b" "$mode" > /dev/null 2> /tmp/tern_maps_time.txt
                s=$(sed -n 's/.*Elapsed (wall clock) time (h:mm:ss or m:ss): //p' /tmp/tern_maps_time.txt | awk -F: '{print $(NF-1) * 60 + $NF}')
                kb=$(sed -n 's/.*Maximum resident set size (kbytes): //p' /tmp/tern_maps_time.txt)
                if awk "BEGIN{exit !($s < $best_s)}"; then best_s=$s; best_kb=$kb; fi
            done
            row="$row | $best_s | $((best_kb / 1024))"
        done
        echo "$row |"
    done
    echo
} 2>&1 | tee -a "$out"

echo "results: $out"
