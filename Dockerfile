# syntax=docker/dockerfile:1

# ---------- build stage: has the compiler, is thrown away afterwards ----------
FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential cmake git ca-certificates libssl-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# Only the gateway is built here; the tests run in CI, not in the image.
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build --target llmgate -j"$(nproc)" \
 && strip build/llmgate

# ---------- runtime stage: only what the gateway needs to run ----------
FROM ubuntu:24.04 AS runtime
ENV DEBIAN_FRONTEND=noninteractive
# "apt-get upgrade" pulls security fixes that the base image does not contain yet (the base tag is rebuilt only now and then).
RUN apt-get update \
 && apt-get upgrade -y --no-install-recommends \
 && apt-get install -y --no-install-recommends libssl3t64 libstdc++6 ca-certificates \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --no-create-home --shell /usr/sbin/nologin llmgate \
 && mkdir -p /etc/llmgate /var/lib/llmgate \
 && chown llmgate:llmgate /var/lib/llmgate

COPY --from=build /src/build/llmgate /usr/local/bin/llmgate
# A demo config so the container runs out of the box. Mount your own over it for real use.
COPY config/docker.example.json /etc/llmgate/llmgate.json

# docker stop sends SIGTERM, then SIGKILL after 10 s. Finish draining a little before that.
ENV LLMGATE_SHUTDOWN_SECONDS=8

USER 10001:10001
VOLUME /var/lib/llmgate
EXPOSE 8080

# "healthy" = GET /health answers 200. Plain bash, so the image needs no curl.
HEALTHCHECK --interval=15s --timeout=3s --start-period=5s --retries=3 \
  CMD ["bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/${LLMGATE_PORT:-8080} && printf 'GET /health HTTP/1.1\\r\\nHost: x\\r\\nConnection: close\\r\\n\\r\\n' >&3 && head -n1 <&3 | grep -q ' 200 '"]

# Exec form: the gateway is PID 1 and receives SIGTERM directly.
ENTRYPOINT ["llmgate", "--config", "/etc/llmgate/llmgate.json"]
