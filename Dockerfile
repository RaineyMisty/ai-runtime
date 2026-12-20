FROM debian:trixie-slim AS builder
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake ninja-build ca-certificates libssl-dev python3 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake --preset release -DBUILD_TESTING=OFF && cmake --build --preset release -j2 && cmake --install build/release --prefix /out

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends libssl3t64 ca-certificates libstdc++6 && rm -rf /var/lib/apt/lists/* \
    && install -d -o 10001 -g 10001 -m 0700 /var/lib/runtime
COPY --from=builder /out/bin/ /usr/local/bin/
COPY --from=builder /out/THIRD_PARTY.md /usr/share/doc/runtime/
COPY --from=builder /out/share/runtime/configs/ /etc/runtime/
COPY configs/container.json /etc/runtime/runtime.json
USER 10001:10001
EXPOSE 8080
HEALTHCHECK --interval=5s --timeout=3s --retries=5 CMD ["runtimectl", "ready", "/etc/runtime/runtime.json"]
ENTRYPOINT ["runtimed"]
CMD ["/etc/runtime/runtime.json"]
