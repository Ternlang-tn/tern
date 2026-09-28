# Linux (epoll) benchmark environment: the same toolchain versions as the macOS runs.
#   docker build -t tern-bench-linux bench/linux
#   python3 bench/linux/run.py        (copies the repo into a container and runs the benchmarks)
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
        clang lld libsqlite3-dev python3 curl ca-certificates time git make pkg-config procps \
    && rm -rf /var/lib/apt/lists/* && ln -s /usr/bin/clang /usr/local/bin/cc
ARG GO_VERSION=1.25.6
RUN curl -fsSL https://go.dev/dl/go${GO_VERSION}.linux-$(dpkg --print-architecture).tar.gz | tar -C /usr/local -xz
ARG RUST_VERSION=1.95.0
ENV RUSTUP_HOME=/usr/local/rustup CARGO_HOME=/usr/local/cargo \
    PATH=/usr/local/cargo/bin:/usr/local/go/bin:/root/go/bin:$PATH
RUN curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain ${RUST_VERSION}
WORKDIR /work
