# Image signing with cosign

CI publishes the image to GitHub's container registry (`ghcr.io/devishigera/llmgate`) and signs it. Anyone can then
check that an image really came from this repository's CI and was not replaced afterwards.

## How it works (keyless)

There is no private key anywhere. For each signing, GitHub gives the workflow a short-lived identity token
(`id-token: write`) that says "this is the workflow `ci.yml` of `devishigera/llmgate` on `main`". cosign exchanges it
at Sigstore for a certificate that lives for a few minutes, signs the image with it, and records the signature in a
public log (Rekor). Nothing to store, rotate or leak.

The job `publish-image` in `.github/workflows/ci.yml`:

1. runs only for pushes to `main`, and only after build/test, clang-tidy, sanitizers and the Docker check passed;
2. `build-image` builds the image twice, **amd64 on an amd64 runner and arm64 on a native arm64 runner**, and pushes
   each one without a tag, identified only by its digest;
3. `publish-image` puts both under one tag, `ghcr.io/devishigera/llmgate:<commit sha>`, so an M-series Mac and an Intel
   server both get the right build from the same tag;
4. signs the combined image by **digest** (the fingerprint of the image contents; a tag can be moved, a digest cannot);
5. verifies the signature straight away, the same way a user would.

Pull requests never publish or sign: they cannot get the extra permissions (`packages: write`, `id-token: write`),
which only this one job has.

## Verify an image yourself

```
brew install cosign
cosign verify ghcr.io/devishigera/llmgate@sha256:<digest> \
  --certificate-identity "https://github.com/devishigera/llmgate/.github/workflows/ci.yml@refs/heads/main" \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com
```

The digest is printed at the end of the `publish-image` job ("Signed ghcr.io/...@sha256:..."). The package must be
public for an anonymous check (GitHub: your profile, Packages, llmgate, Package settings, Change visibility).
A modified image, or one signed by any other workflow or branch, fails this command.

## Limits (on purpose)

- Signing proves where an image came from. It does not stop the cluster from running an unsigned one; that needs an
  admission policy (for example Kyverno or Sigstore policy-controller), which is not set up here.
- The kind demo still runs the locally built `llmgate:dev`; the Helm chart can use the published image with
  `--set image.repository=ghcr.io/devishigera/llmgate --set image.tag=<sha>`.
- The first published image (commit `1f7382e`) was amd64 only and could not run on an arm64 Mac (`no match for
  platform in manifest`). That is why the build is now split per architecture.
- If the first push fails with a 403, the package was not linked to the repository. Adding the label
  `org.opencontainers.image.source=https://github.com/devishigera/llmgate` to the Dockerfile fixes that.
