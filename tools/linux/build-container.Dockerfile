# The machine GitHub builds the Linux version on, as a container, for any PC with Podman or Docker:
#   podman build -t buffrx-build -f tools/linux/build-container.Dockerfile tools/linux
FROM ubuntu:24.04
COPY build-packages.txt /
RUN apt-get update -q && xargs -a /build-packages.txt apt-get install -qy --no-install-recommends ca-certificates curl git file g++ make perl python3 xz-utils zstd \
 && curl -fsSL https://deb.nodesource.com/setup_24.x | bash - && apt-get install -qy nodejs && rm -rf /var/lib/apt/lists/*
ENV RUSTUP_HOME=/opt/rustup PATH=/opt/cargo/bin:$PATH
RUN curl -fsSL https://sh.rustup.rs | CARGO_HOME=/opt/cargo sh -s -- -y --profile minimal --default-toolchain stable
