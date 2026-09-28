# The build environment for `ternc --target linux-static`: clang + musl on Alpine, so
# programs link fully statically and run on any Linux distribution.
FROM alpine:3.20
RUN apk add --no-cache clang build-base sqlite-dev sqlite-static curl
