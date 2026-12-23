# Runtime image for the VM (OCI arm64, Azure amd64). CI builds the binaries natively on
# ubuntu-24.04-arm and ubuntu-24.04 (same toolchain and vcpkg
# cache as the test jobs) and this only packages them, so no compiler here.
# vcpkg's Linux triplets link dependencies statically; the binaries need only glibc/libstdc++.
FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends ca-certificates tini zstd \
 && rm -rf /var/lib/apt/lists/*
COPY build/release/apps/tv-recorder/tv-recorder build/release/apps/tv-recorder/tv-inspect \
     infra/image/tv-retention /usr/local/bin/
# Every binary must resolve its shared libraries in this image.
RUN ! ldd /usr/local/bin/tv-recorder /usr/local/bin/tv-inspect | grep -q 'not found'
# The VM runs the container as the host's tickvault user (--user); default to nobody.
USER 65534:65534
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["tv-recorder", "--config", "/etc/tickvault/tickvault.toml"]
