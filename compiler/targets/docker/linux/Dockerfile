# The Linux build environment for `ternc --target linux` / `linux-x86_64`:
# clang and SQLite on Debian. ternc builds it on first use (docker build -t tern-linux-<arch>).
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends clang libsqlite3-dev curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*
