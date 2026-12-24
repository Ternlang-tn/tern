#!/bin/sh
# Optimized production build. Cargo fetches any missing dependencies.
set -eu
cd "$(dirname "$0")"
command -v cargo >/dev/null 2>&1 || PATH="$HOME/.cargo/bin:$PATH"
command -v cargo >/dev/null 2>&1 || { echo "cargo not found: install Rust from https://rustup.rs" >&2; exit 1; }
exec cargo build --release --locked
