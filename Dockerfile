# Build stage: compiler and build tools only. CMake downloads the C++ dependencies.
FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake ninja-build ca-certificates \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# Tests run in CI; the image needs only the simulator and the benchmarks.
RUN cmake --preset release -DKSIM_BUILD_TESTS=OFF \
 && cmake --build --preset release

# Runtime stage: the two binaries, the example inputs and the web UI, run as a non-root user.
FROM ubuntu:24.04
COPY --from=build /src/build/release/apps/ksim /src/build/release/bench/ksim_bench /usr/local/bin/
COPY examples /app/examples
# `ksim serve` reads the UI from ./web by default.
COPY web /app/web
WORKDIR /app
USER ubuntu
ENTRYPOINT ["ksim"]
# With no arguments the container runs the four-strategy comparison on the sample trace.
# Web UI: docker run --rm --init -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0
CMD ["compare", "--cluster", "examples/cluster.json", "--trace", "examples/sample-trace.csv", \
     "--strategy", "examples/strategy-default.json", "--strategy", "examples/strategy-dp.json", \
     "--strategy", "examples/strategy-firstfit.json", "--strategy", "examples/strategy-ffd.json"]
