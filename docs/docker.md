# Running LLMGate in Docker

The image is built in two stages: the first compiles the gateway (it has the compiler and
is thrown away), the second contains only the gateway binary and the few libraries it needs.
It runs as a non-root user (uid 10001).

## Build

```
docker build -t llmgate:dev .
```

The first build downloads the dependencies (cpp-httplib, nlohmann/json, GoogleTest) and
compiles in Release mode, which takes several minutes. Later builds reuse the cache.

## Run

The image contains a demo config (`config/docker.example.json`): listens on port 8080,
epoll engine, a mock provider, a WAL in `/var/lib/llmgate`, and one key.
The demo key is `lg_live_docker_demo` (public, for trying things out only).

```
docker run -d --name llmgate -p 8080:8080 -v llmgate-data:/var/lib/llmgate llmgate:dev
curl -s localhost:8080/health
curl -s -H 'Authorization: Bearer lg_live_docker_demo' \
  -d '{"model":"m","messages":[{"role":"user","content":"hi"}]}' localhost:8080/v1/chat
docker logs llmgate
```

- `-v llmgate-data:/var/lib/llmgate` keeps the budget log across container restarts.
  Without it the log disappears with the container.
- A folder from the host (`-v $PWD/data:/var/lib/llmgate`) must be writable by uid 10001.
- `docker ps` shows `healthy` once `GET /health` answers 200 (the image's health check).

## Your own config

Mount a file over the demo config. The gateway must listen on `0.0.0.0`, not `127.0.0.1`,
or it cannot be reached from outside the container.

```
docker run -d --name llmgate -p 8080:8080 \
  -v $PWD/my-config.json:/etc/llmgate/llmgate.json:ro \
  -v llmgate-data:/var/lib/llmgate llmgate:dev
```

To use Ollama running on the host machine, set the provider URL to
`http://host.docker.internal:11434` and add `--add-host=host.docker.internal:host-gateway`
to `docker run` (Docker Desktop on macOS already knows that name).

Real keys: put only the SHA-256 of a key in the config (`printf 'KEY' | sha256sum`), and
never bake a real config into the image.

## Stopping

`docker stop llmgate` sends SIGTERM. The gateway stops accepting connections, finishes
running requests and streams, writes the final budget snapshot and exits with code 0.
Docker waits 10 seconds before SIGKILL, so the image sets `LLMGATE_SHUTDOWN_SECONDS=8` to
finish first. If you raise that value, stop with a longer grace period:
`docker stop -t 30 llmgate`.

## Checks

```
docker run --rm --entrypoint id llmgate:dev                                 # uid=10001, not root
docker image ls llmgate:dev                                                 # image size
docker run --rm --entrypoint ldd llmgate:dev /usr/local/bin/llmgate | grep "not found"   # prints nothing
docker run --rm --entrypoint sh llmgate:dev -c 'which gcc cmake git'        # prints nothing: no compiler in the image
```
