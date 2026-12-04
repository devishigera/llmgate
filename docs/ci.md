# Continuous integration

Every pull request, and every push to `main`, runs `.github/workflows/ci.yml`.
Five checks run in parallel on `ubuntu-24.04`. All five must be green before a branch is merged.

| Check | What it does | Fails when |
|-------|--------------|------------|
| Build and test (Linux, Release) | Release build, then `ctest` | a test fails twice in a row |
| Static analysis (clang-tidy) | clang-tidy on every file in `src/`, using `.clang-tidy` | any finding (`WarningsAsErrors`) |
| Sanitizers (ASan + UBSan) | Debug build with `-fsanitize=address,undefined`, then `ctest` | a memory error, a leak or undefined behaviour |
| Sanitizers (TSan) | Debug build with `-fsanitize=thread`, then `ctest` | a data race or a lock-order problem |
| Docker image | builds the image, runs `tools/docker_smoke.sh`, scans it with Trivy | the smoke test fails, or Trivy finds a fixable HIGH or CRITICAL vulnerability |

## Why the jobs differ

- **Retry.** The normal test job reruns a failed test once (`--repeat until-pass:2`), because a few tests
  depend on timing and the hosted runners are small and shared. The sanitizer jobs never retry:
  a race that appears now and then is exactly what they are there to catch.
- **TSan on GitHub runners.** The runners randomise memory addresses with 32 bits, which crashes
  ThreadSanitizer. The job runs `sudo sysctl vm.mmap_rnd_bits=28` before building.
- **clang-tidy version.** The runner ships clang-tidy 18, the same version used while writing the
  checks, so local and CI results match. What is switched off, and why, is written in `.clang-tidy`.
- **Trivy.** Findings that have no fix yet are ignored (`ignore-unfixed`). The action is pinned to the
  immutable release `0.35.0`, because older tags of `trivy-action` were hijacked in March 2026.

## Reproducing a job on your own machine

Sanitizers (Linux, g++ or clang):

    cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -O1 -g" \
      -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
    cmake --build build-asan -j
    ctest --test-dir build-asan --output-on-failure

For TSan use `-fsanitize=thread` in both places.

clang-tidy:

    cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    git ls-files 'src/*.cpp' | xargs clang-tidy -p build --quiet

Docker image and smoke test:

    docker build -t llmgate:ci .
    tools/docker_smoke.sh llmgate:ci
