# The build environment for `ternc --target linux-static`: clang + musl on Alpine, so
# programs link fully statically and run on any Linux distribution. compiler-rt and llvm17
# (llvm-profdata) are for profile-guided builds (tern build --profile-generate / -use).
FROM alpine:3.20
RUN apk add --no-cache clang build-base sqlite-dev sqlite-static curl compiler-rt llvm17
