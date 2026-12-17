# Shared S3-compatible cache backend — trust boundary, credentials, setup

Doc 68 ("Shared Build Cache and Lean Worktrees") S3.1.
The ruling is: a per-machine **local** sccache
disk cache stays the default for every runner; an **opt-in** S3-compatible
shared backend (MinIO on the Kaarne server host is the reference setup) is
configured **once**, in instance settings, and delivered to every runner
through the generated build-profile environment — never by editing a
project's own repo.

## What Kaarne does and does not do

- Kaarne persists `cache_backend` (`local` | `s3`), `cache_s3_endpoint`,
  `cache_s3_bucket`, `cache_s3_region`, `cache_s3_key_prefix`, and
  `cache_s3_use_ssl` in `config.json` (`kaarne --set-cache-backend`, doc 68
  S0.3b/S2.6/S4.2's own instance-settings pattern —
  `Orchestrator::RootsConfig`). Every value has an `KAARNE_CACHE_BACKEND`
  / `KAARNE_CACHE_S3_*` env-var override, same env > config.json > default
  precedence as every other root/setting in that file.
- Kaarne generates `SCCACHE_BUCKET`, `SCCACHE_ENDPOINT`, `SCCACHE_REGION`
  (`--region`'s value, or `"auto"` when never set — sccache's own
  `docs/S3.md` treats this as effectively required once a custom
  endpoint is in play, not truly optional, and Kaarne's whole design here
  is "custom endpoint always set"), `SCCACHE_S3_KEY_PREFIX`, and
  `SCCACHE_S3_USE_SSL` into
  every worktree's `CMakeUserPresets.json`, `kaarne-build.bat`, and
  `kaarne-build.sh` — **only** after a short reachability probe against
  the configured endpoint succeeds at provisioning time (see "Fallback"
  below). `SCCACHE_DIR` (the local disk cache) is always generated
  regardless of backend — it is the fallback path, never removed.
- Kaarne **never** generates, reads, stores, or transmits
  `AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY` (or any other AWS
  credential material) anywhere — not in `config.json`, not in any
  generated preset/launcher file, not over the wire to a runner. There is
  no CLI flag, config key, or env var Kaarne defines for a credential.
  `worktree_test.cpp`'s own leak test (the same one that already proves
  the daemon token and this machine's `%USERPROFILE%` never leak into a
  generated launcher) asserts this directly: fake
  `AWS_ACCESS_KEY_ID`/`AWS_SECRET_ACCESS_KEY` values set in the *test
  process'* own environment never appear — neither the values nor even
  the variable names — in `kaarne-build.bat`, `kaarne-build.sh`,
  `CMakeUserPresets.json`, or `.mcp.json`.
- sccache itself reads AWS credentials from its **own** process
  environment at spawn time — via `AWS_ACCESS_KEY_ID`/
  `AWS_SECRET_ACCESS_KEY`/`AWS_SESSION_TOKEN`, or the standard AWS
  credential chain (an instance profile, `~/.aws/credentials`, etc.), per
  sccache's own `docs/S3.md`. **The operator is responsible for setting
  those in whichever process actually runs sccache**:
  - The shared sccache server (`<cache root>\bin\sccache.exe`, on the
    owner's machine `C:\Projects\ws\cache\bin\sccache.exe`; port
    4227) started by `scripts/dev/run-live-server.bat` — set them in that batch
    file's own environment (or the Windows service/account it runs
    under), never in a file Kaarne generates or tracks in git.
  - A remote runner's own sccache instance — set them in that
    runner's own environment the same way. Kaarne's command-channel
    delivery (see "Runner delivery" below) carries the non-secret
    `SCCACHE_*` config only; the runner's operator still owns its
    credentials independently.

## Trust boundary — who may write

A shared bucket is a shared trust boundary: **write access to the bucket
is the ability to poison the compiler cache for every runner that reads
it.** A malicious or compromised write-capable credential could plant a
crafted object under a cache key that a legitimate build would later
read back as if it were the real compiler output — a supply-chain risk,
not just a correctness one.

- **Write-capable credentials** (`s3:PutObject`/`s3:GetObject` on the
  bucket, scoped to `cache_s3_key_prefix` when the bucket is shared with
  other tenants) should be handed out narrowly — to machines/processes
  you trust to produce correct compiler output, i.e. the shared sccache
  server and any runner you administer directly. Treat them like any
  other build-infrastructure secret: not committed, not logged, rotated
  if a runner is decommissioned or compromised.
- **Read-only credentials** (`s3:GetObject` only) are the right default
  for an untrusted or semi-trusted runner (e.g. a contributor's own
  machine, a lower-trust CI lane): it benefits from the shared cache's
  hits without being able to write a poisoned object into it. sccache
  degrades gracefully to "every write fails, every read that hits still
  works" when its credentials lack `PutObject` — cache misses simply
  compile locally instead of being written back.
- Kaarne has no mechanism to enforce or verify which credential tier a
  given runner actually holds — that's entirely the bucket policy
  (IAM/MinIO policy) the operator configures on the S3-compatible
  service itself, outside Kaarne.
- sccache itself also ships `SCCACHE_S3_RW_MODE=READ_ONLY` (default
  `READ_WRITE`, per `docs/S3.md`) — a second, sccache-level belt-and-
  braces option an operator can set directly in an untrusted runner's own
  environment, independent of (and in addition to) scoping that runner's
  actual bucket credentials read-only. Kaarne does not set this for you
  (it isn't one of this task's own settings, doc 68 §3 design item 1) —
  it's a real, documented sccache flag worth knowing about for a
  lower-trust runner.
- `SCCACHE_S3_NO_CREDENTIALS` (sccache's own flag for a fully public,
  anonymous-read bucket) is deliberately **not** wired up by Kaarne: a
  compile cache that anyone can write to without any credential at all
  is the poisoning risk above with no mitigation whatsoever, and the
  shared cache this task builds is meant to be writable (cache misses
  populate it) — an anonymous-read-only bucket can't serve that purpose
  for the primary write-capable runners anyway. An operator who
  genuinely wants a public, read-only mirror can still set
  `SCCACHE_S3_NO_CREDENTIALS` by hand in that specific runner's own
  environment; Kaarne just never sets it for them.

## Fallback — sccache does not tier local + remote

sccache's own remote storage is **not** tiered with its local disk cache
(`docs/S3.md`: sccache does not currently support a fallback cache) — a
configured-but-unreachable S3 endpoint is a hard, per-compile error
inside sccache itself, not a silent local-cache fallback. Kaarne owns that
fallback decision instead, once, at worktree-provisioning time:
`Worktree::sccache_environment()` runs a short (2 s connect / 3 s
read/write timeout) reachability probe (`CacheBackendProbe::
probe_s3_endpoint_reachable` — a bare `GET /` against the endpoint; any
HTTP response, even a 403/404, counts as reachable, since this is a
connectivity check, not a credentials/bucket check) before ever writing
`SCCACHE_BUCKET`/`SCCACHE_ENDPOINT`/etc. into a generated preset or
launcher. If the probe fails, Kaarne logs
`[kaarne] cache backend "s3" configured (endpoint ...) but unreachable at
provisioning time -- falling back to the local disk cache (SCCACHE_DIR)`
and generates the local-only environment instead — the worktree still
builds, just without the shared cache, exactly as if `cache_backend`
were `local`. The probe result is memoized for a few seconds per
endpoint (one provisioning pass calls `sccache_environment()` from
several sites — the CMake preset writer, both generated launchers, the
Cargo detector — and would otherwise re-probe the same endpoint
repeatedly).

## Runner delivery — status

The env this doc describes reaches every CMake/Cargo launcher/preset
through the existing writers Doc 68 S1.1/S2.1/S2.4 already built
(`write_cmake_user_presets`, `generate_kaarne_build_bat`,
`generate_kaarne_build_sh`, `BuildProfileDetector.cpp`'s Cargo branch) —
no launcher-generator architecture changed for this task, only the
fields those writers emit. For remote runners specifically:
this task did not find (and did not build) a build-profile env channel
already wired from a runner's own command-channel delivery path into
these generated files — that integration is a separate gap to close,
not something this task should have built speculatively. Until that
lands, an S3 cache backend configured via `kaarne --set-cache-backend`
reaches every **locally-provisioned** worktree (the orchestrator's own
`worktree:true` launch path, on this machine) correctly; a remote runner
would need its own copy of the same generated files (or a future plan
58 delivery mechanism) to see the same environment.

## Setup

1. Run an S3-compatible object store somewhere reachable from every
   runner that should share the cache — MinIO on the Kaarne server host
   is the reference setup this doc's own E2E evidence used
   (`minio.exe server --address <host>:<port> <data-dir>`).
2. Create a bucket for the cache (any name), and — per the trust-boundary
   section above — a write-capable credential for the shared sccache
   server / trusted runners, and (optionally) a read-only credential for
   untrusted runners.
3. Set `AWS_ACCESS_KEY_ID`/`AWS_SECRET_ACCESS_KEY` in the **shared
   sccache server's own environment** (`scripts/dev/run-live-server.bat`, or the
   service/account it runs under) — never in a file Kaarne tracks.
4. `kaarne --set-cache-backend s3 --endpoint <url> --bucket <name>
   [--region <region>] [--prefix <key-prefix>] [--use-ssl true|false]`
   — persists the non-secret config once, instance-wide.
5. `kaarne --show-roots` prints `cache_backend`, and — only once backend
   is `s3` — `cache_s3_endpoint`/`cache_s3_bucket`/`cache_s3_region`/
   `cache_s3_key_prefix`/`cache_s3_use_ssl`. Never a secret: there isn't
   one to print.
6. Provision (or re-provision) a worktree — its generated
   `CMakeUserPresets.json`/`kaarne-build.bat`/`kaarne-build.sh` now carry
   the `SCCACHE_BUCKET`/`SCCACHE_ENDPOINT`/... environment, assuming the
   reachability probe succeeded (see "Fallback" above; check the
   provisioning log line if it silently stayed local-only).
