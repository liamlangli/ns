# Vision site

Run these commands from `nscode/ns_vision` with the SDK on your path.

- `nsc run scripts/build.ns` builds the WebAssembly app and demo, checks the sources, packages the site and runs browser tests locally.
- `NS_STAGE_ONLY=1 nsc run scripts/deploy.ns` also creates a release archive in `.bin/` without uploading it.
- `nsc run scripts/deploy.ns` builds, publishes and verifies a release. Set `DEPLOY_BUILT=1` to reuse the existing `.bin/release/`.
- `DEPLOY_VERIFY_RELEASE=20260101T000000Z nsc run scripts/deploy.ns` verifies an existing release against `.bin/release/`. Substitute the published release ID.

The deployment host defaults to `lang` and the public URL to `https://liamlangli.com`. Override them with `DEPLOY_HOST` and `DEPLOY_URL`. The Linux host needs `flock`, GNU coreutils and an installed NS SDK. Set `NS_REMOTE_NS` to the remote executable path if `ns` is outside the SSH path. The publisher uploads the archive and compiled [remote script](publish_remote.ns), checks the SHA-256 digest, backs up the previous homepage and switches the symlink atomically.

For the separate portable renderer, see [Windows benchmarks](../BENCHMARK.md).
