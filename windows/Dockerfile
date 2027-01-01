# What it takes to build Lightswitch for Windows on another system, all from Debian's own packages.
FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ g++-mingw-w64-x86-64-posix imagemagick libsqlite3-dev nsis && rm -rf /var/lib/apt/lists/*
