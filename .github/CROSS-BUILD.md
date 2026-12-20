# Faster kernel and Mesa builds: build once, cross-compile, keep provenance

Status: design, phase 1 in this pull request (`.github/workflows/kernel-xbuild.yml`).
Covers the kernel (this repository) and Mesa, and how the distribution
repositories (fedora-aurora, alarm-aurora, debian-aurora, nixos-aurora) could
reuse one build. The org-wide rule in section 4 ("which channels may use what")
should move to agent-guidelines `policy/` once phase 1 has run for a while; it
lives here first because the first workflow that needs it is here.

Goal (Ryan): "Just drop these multi hour builds to like 15m", without weakening
signing or provenance.

## 1. Summary

1. **Build once.** Today the same kernel is compiled four times per change
   (linux release, Fedora 44, Fedora 45, ALARM) and Mesa five times (Fedora 44,
   Fedora 45, ALARM, plus the FEX guest builds). Build each source commit once,
   in the source repository, and let the distributions repackage the attested
   result. This saves the most compute, and it is the only change here that
   does not need a new trust argument: the artifact keeps coming from a
   GitHub-hosted or Namespace job with an attestation, which the distribution
   jobs already know how to verify.
2. **Faster runners for the one remaining build:** Ubicloud `standard-30-arm`
   (live since 2026-12-21, behind `AURORA_UBICLOUD_ARM64`) for the heavy arm64
   jobs, native, attested like Namespace.
3. **x86 cross builds on our own machines (this PR)** are a check only:
   unsigned, unattested, never published. They become a release input only after
   an independent rebuild shows the output is bit-identical (section 5).

Recommended order: phase 1 (this PR, x86 cross check, no release impact) →
phase 1b (build-once for the kernel: one config, one artifact contract) →
phase 2 (Mesa build-once; reproducibility gate) → phase 3 (only if the gate holds:
x86-built artifacts as a release input, re-verified by an independent hosted
rebuild).

## 2. Where the time goes today

Measured from GitHub Actions job data, 2026-12-19/20, successful runs only,
all on `namespace-profile-linux-arm64-8x16` (8 vCPU, 16 GB):

| Build | Job wall time | Runs |
| --- | --- | --- |
| linux `kernel-release` build (fleet config, ccache warm) | 65-70 min, of which "compile and link" 59 min | 5 |
| fedora-aurora `rpm (44/45, kernel-aurora)` | 54-60 min each, two releases | 9 |
| alarm-aurora `build (linux-aurora)` | 74-82 min | 4 |
| fedora-aurora `rpm (44/45, mesa-aurora)` | 128-161 min each, two releases | 14 |
| alarm-aurora `build (mesa-aurora)` | 46-55 min | 5 |
| fedora-aurora `rpm-x86 (mesa-aurora-fex-guest)` (hosted x64) | 23-44 min each | 18 |

Per source commit that is roughly 4 kernel builds (about 250 runner-minutes) and
3 arm64 Mesa builds (about 340 runner-minutes), before images.

The kernel-release build is not compile-bound. Run 50587252826 had 26,732 of
26,761 cacheable compiles as ccache direct hits (99.9 %), yet the `CC [M]` phase
still ran from 05:51 to 06:38 and per-module `BTF [M]` another 10 minutes. With
DWARF (needed for BTF) the object tree is 23 GB (measured, section 6), so on
8 vCPUs a warm cache saves little: I/O, make, linking and pahole dominate.
More cores and faster disks help more than cache tuning.

A cold x86 cross build of the same commit took 69 minutes of compile and link
at `-j8` (section 6), about what the native build needs with a warm cache.

## 3. Threat model

Assets: the kernel and Mesa binaries we publish (Edge, Nightly, stable) and the
packages and images built from them. Their provenance today: built on
GitHub-hosted or Namespace runners from a ref on `main` or a `v*` tag, with
`actions/attest-build-provenance`; consumers verify with
`gh attestation verify ... --deny-self-hosted-runners` (fedora-aurora
`rpm_provenance.py`, `verify-edge-base.py`, `publish-edge.yml`, `images.yml`).

Self-hosted x86 runners (buildbox, ci-8700k): ephemeral KVM guests, one job per
VM, firewall, no secrets (`work/swarm/tools/ci-runners/README.md`). Still:

- **A compromised self-hosted runner, host or build dependency can produce a
  malicious binary together with a matching SHA256SUMS.** Every checksum the
  builder computes describes what the builder chose to output. A checksum check
  in a later job only proves the bytes were not changed *after* the build
  (artifact storage, transport). It says nothing about whether the build was
  honest. The same is true of an attestation produced on that runner: it would
  only record "a self-hosted runner said so".
- The cross toolchain (upstream LLVM x86_64 release, rustup x86_64 toolchain)
  is a different binary from the arm64 one used natively. Same source version,
  but a separate supply chain to pin and verify.
- Same-repo PR code runs in the VM (accepted for checks today, contained by the
  VM). Fork PRs never reach these runners (runner-group pinning to
  `@refs/heads/main` files, job `if:`, the in-VM job-started hook).
- Module signing: the build generates a signing key and embeds its certificate
  in the kernel image (`CONFIG_MODULE_SIG_ALL`, `certs/signing_key.pem`). A
  kernel built elsewhere carries a certificate generated elsewhere, so moving the
  build off a trusted runner also moves the choice of which modules the kernel
  trusts. Any later phase has to sign in the trusted job (section 5).

Mitigations, in the order we apply them:

1. **Never consume.** Phase 1 artifacts are not inputs to any signed, attested,
   published or packaged output. Nothing changes for Edge, Nightly or stable.
2. **Trusted refs only.** Self-hosted builds run only for `main` pushes,
   dispatches on `main`, and labelled same-repo PRs through
   `pull_request_target` (workflow file from `main`). No fork PRs, no bots.
3. **Reproducibility first.** `kernel-release-build.sh` already pins
   `KBUILD_BUILD_TIMESTAMP/USER/HOST/VERSION`. Section 6 compares an x86 cross
   build with the native build of the same commit. The device trees match. The
   image and modules differ, because ccache path rewriting in the native job
   leaks build paths into the kernel. The cross compiler itself is not a
   cause.
4. **Independent rebuild before trust.** An x86-built artifact may become a
   release input only when a GitHub-hosted (or Namespace/Ubicloud) job rebuilds
   it, or a random sample of it on every run plus the full build on a schedule,
   and gets the same bytes. Then the hosted job attests and signs; the
   attestation names the hosted rebuild, not the self-hosted runner. This is
   the only mitigation that defends against a dishonest builder; the rest limit
   exposure.
5. **Builder identity on record.** When an x86 artifact is consumed for
   anything beyond a check, its attestation must record the runner (self-hosted,
   runner name, image) so `--deny-self-hosted-runners` keeps rejecting it
   wherever a consumer has not opted in.
6. **Stable stays where it is** until the reproducibility gate has held for
   a full release cycle.

## 4. Which channels may use x86-built artifacts

| Consumer | Phase 1 (this PR) | Phase 3 (gate holding) |
| --- | --- | --- |
| PR checks (build breaks, warnings, timings) | yes: report only | yes |
| Edge kernel (`aurora-edge`) | no; Edge keeps the native build. The cross build of the same commit is a comparison only | yes, if the hosted rebuild of the same commit matches bit for bit; hosted job signs and attests |
| Nightly (`aurora-nightly`) | no | only after Edge has used it for a release cycle without a mismatch |
| stable (`v*`), distribution packages, images | no | no change planned; stays native + attested |

## 5. Phases

### Phase 1 (this PR): x86 cross-build check

`kernel-xbuild.yml`: on `[self-hosted, linux, x64, aurora-buildbox]` it runs
`.github/scripts/kernel-release-build.sh` (the release build script, unchanged)
with the pinned x86_64 toolchain, for labelled same-repo PRs, dispatches on
`main`, and `main` pushes while `AURORA_XBUILD=on`. It uploads the `dist/`
directory (Image, zboot EFI, modules and dtbs tarballs, config, System.map,
Arch packages, `SHA256SUMS`) as a workflow artifact. A hosted `verify` job
downloads it, checks every file against `SHA256SUMS` and against the digest the
build job passed through its job outputs, checks that the image and a module are
arm64, and writes the build time next to the native `kernel-release` build of
the same commit. Uses `-aurora-ci` / `linux-aurora-ci-bin`, like a
`publish: none` dispatch of `kernel-release.yml`.

No compiler cache: under the runner rules, trusted `main` runs must never read
cache entries a PR run wrote, and every VM starts clean, so each run is a
cold build. The job installs the arm64 cross C library
(`gcc-aarch64-linux-gnu`, `libc6-dev-arm64-cross`) so that Kconfig's
`CC_CAN_LINK` probe gives the same answer as on the native runner; the
measurement in section 6 lacked it.

Capacity: the general buildbox slots are 4 vCPU / 7 GB / 60 GB VMs whose disks
live on the buildbox root filesystem, which ran between 18 and 38 GB free while
this was measured. One kernel build writes about 30 GB. Before `AURORA_XBUILD`
goes `on` for every main push, give this workflow a bigger slot with its own
disk (ci-8700k has 900 GB free on `/srv/ci-runners`; the Threadripper 2970WX
host when it arrives) behind a dedicated label.

### Phase 1b: build-once kernel

Artifact contract (already produced by `kernel-release.yml` for every Edge,
Nightly and stable build): `Image-<krel>.gz`, `zboot-<krel>.efi`,
`modules-<krel>.tar.zst`, `dtbs-<krel>.tar.zst`, `config-<krel>`,
`System.map-<krel>`, the Arch runtime and headers packages, `kernel.release`,
`source.commit`, `SHA256SUMS`, each with a build provenance attestation.

A distribution packaging job verifies and repackages:

```sh
gh release download aurora-edge -R aurora-silicon/linux -D k
cd k && sha256sum --strict -c SHA256SUMS
for f in $(awk '{print $2}' SHA256SUMS); do
  gh attestation verify "$f" --repo aurora-silicon/linux \
    --signer-workflow aurora-silicon/linux/.github/workflows/kernel-release.yml \
    --source-ref refs/heads/main --source-digest "$(cat source.commit)" \
    --deny-self-hosted-runners
done
```

(`--source-ref refs/tags/v<X.Y.Z>` for stable.) Then it builds an RPM, a
pacman package or a deb from the verified files, with no compiler.

What has to change first, honestly:

- **One configuration.** The release uses `aurora_defconfig` + `asahi.config`
  (arm64 defconfig base, about 5,950 modules). The Fedora and ALARM packages use
  their own Apple-only configurations; each differs from the release config in
  about 6,000 options. Build-once needs one shared config (or one shared
  "distribution" flavour built once next to the fleet one).
- **One kernel release string.** `kernel.release` is compiled into the image and
  every module's vermagic. Fedora uses `-<release>.aarch64`, ALARM `-ARCH` (its
  boot-bundle DTB discovery depends on it), the release `-aurora-*`. A shared
  binary needs one naming scheme and the ALARM DTB lookup changed.
- **Out-of-tree modules signed with the build key.** Both distributions build
  `apfs` and `tools/aurora-userpages` in the kernel job so `apfs.ko` is signed
  with the per-build key. Either the shared build includes them, or the
  distributions sign with a key whose certificate is in the image
  (`CONFIG_SYSTEM_EXTRA_CERTIFICATE` reserves 4 KiB for one).
- **Toolchains.** Fedora and ALARM build with their own distribution LLVM and
  Rust; the release pins upstream LLVM and rustup. For the kernel this is a
  choice, not an ABI constraint: the kernel does not link against userspace.
  Native per-distribution compilation stays required for userspace that links
  distribution libraries (Mesa, see below), and for `%check`/package tests that
  must run on arm64.

Saving: three of four kernel builds per commit (about 190 runner-minutes).

### Phase 2: Mesa

Mesa links distribution libraries (libdrm, LLVM for llvmpipe/rusticl, wayland,
expat, zstd, glibc symbol versions), so a single Mesa binary cannot serve Fedora
44, Fedora 45, Arch and Debian. Options, best first:

1. **Build once per distribution ABI, not per package format.** Fedora 44 and
   45 are two ABIs; ALARM and Omarchy already share one build. Keep that, and
   cut each build's time (Ubicloud 30-arm, ccache keyed per ABI on the
   trusted runner, no LTO on PR checks only).
2. **Cross-compile Mesa on x86** with a meson cross file and the distribution's
   arm64 sysroot (Fedora: `dnf --installroot --forcearch=aarch64` of the
   BuildRequires; ALARM: the signed ALARM root filesystem the build already
   uses). Compilation moves to x86; packaging, `%check` and anything that runs
   target binaries (shader cache warmers, tests) stays native or under QEMU.
   Same trust rules as the kernel: check only until reproducible and rebuilt.
3. NixOS already does build-once: `checks.yml` builds natively, `publish-cache.yml`
   signs the narinfo in a protected job (`NIX_CACHE_SIGNING_KEY`, environment
   `testing-signing`), `mirror-cache-r2.yml` serves it at
   `https://pkgs.aurorasilicon.org/nixos-aurora/cache`, and `images.yml` imports
   the commit's verified kernel and Mesa builds instead of rebuilding them. The
   remaining gap noted in `images.yml` is kernel-derived tools (cpupower) that
   are not in the cache.

### Phase 3: x86 artifacts as a release input (only if phase 2's gate holds)

The self-hosted job builds, the hosted job rebuilds (all, or a random sample of
objects plus a full rebuild nightly), compares, and on a match strips the
throwaway module signatures, signs with the release key, and attests. A
mismatch fails the release and files an issue. Until then: section 4.

## 6. Measurements for this design

Commit b51f5ce31f7e (main, 2026-12-20), compared with its native Edge build,
kernel-release run 50587252826 (artifact `kernel-edge-b51f5ce3...`, still
downloadable for 7 days).

Cross build: the unchanged `.github/scripts/kernel-release-build.sh` (same
`LOCALVERSION`, `KBUILD_BUILD_*`), upstream LLVM 22.1.6 Linux-X64 release
(sha256 c5ac8ef8...), rustup 1.97.1 x86_64 with rust-src, bindgen-cli 0.73.2,
pahole 1.31 from the host's packages. Run on ci-8700k (i7-8700K, 6 cores / 12
threads, Ubuntu 26.04) at `-j8`, nice 10, while its three CI VMs were
running jobs; no ccache, so every object was compiled. The runner paths
(`/home/runner/work/linux/linux`, `/home/runner/work/_temp/out`, the
toolchain under `/home/runner`) were reproduced with bubblewrap. The buildbox was
the first choice, but its root and store disks were at 18-23 GB free and the disk
guard stopped two attempts at the 20 GB floor.

| | Native, kernel-release run 50587252826 | x86 cross, ci-8700k |
| --- | --- | --- |
| Host | Namespace linux-arm64-8x16 | i7-8700K, shared with 3 CI VMs |
| Jobs | 8 | 8 |
| Compiler cache | ccache, 99.9 % direct hits | none (cold) |
| "Kernel compile and link" | 3551 s (59.2 min) | 4134 s (68.9 min) |
| Whole build job | 65-70 min (5 runs) | about 72 min (with toolchain setup: LLVM download and unpack 1.5 min, bindgen build 1 min on 32 cores) |
| Object tree | (not measured) | 23 GB |

Reproducibility (cross build against the native artifact; module signatures
and the embedded signing certificate are excluded because both are per build
by design):

- Device trees: 1631 of 1631 identical.
- Kernel image: same size and the same section boundaries (`_text`,
  `__init_begin`, `_edata`, `_end` all equal), but not identical. Inside
  `.text` only `lib/dynamic_debug.c` changed size; the rest moves with it.
- Modules: 5953 in each. 876 differ only in `.BTF` and the build id. 5077 also
  differ in `.rodata`, relocations and symbols.
- `.config`: `CONFIG_CC_CAN_LINK=y` is missing from the cross build because the
  x86 host had no arm64 C library to link test programs against; the
  measurement host's OpenSSL 3.5 also added `CONFIG_OPENSSL_SUPPORTS_ML_DSA`.
  Neither option changes kernel code.

Causes found:

1. **The native build is not reproducible either.** `kernel-release.yml` sets
   `CCACHE_BASEDIR` to the workspace while the object tree is outside it, so
   ccache rewrites the source paths it passes to clang to
   `../../linux/linux/...`. Those paths end up in the kernel (UBSAN source
   locations, `__FILE__`, debug data). Compiling `crypto/rmd160.c` by hand
   with those relative paths reproduced the native artifact's string exactly.
   Built without ccache, the cross build has the absolute path. So the
   native output depends on whether ccache took part, before any cross
   compiling comes into it.
2. **The compiler host does not matter.** The arm64 LLVM 22.1.6 release, run
   under QEMU user emulation with the same command line, produced a
   `lib/dynamic_debug.o` bit-identical to the x86-hosted cross compiler's.
   Rebuilding objects in the same tree gave identical results.
3. **BTF depends on the pahole build.** The measurement used the host's pahole
   1.31 package (newer elfutils); the workflow builds pahole 1.31 from source
   on Ubuntu 24.04 the same way `kernel-release.yml` does.

Before a byte comparison can work as a gate (phase 2): build both sides with
`KCFLAGS=-ffile-prefix-map=<srctree>/=` (or drop `CCACHE_BASEDIR` in
`kernel-release.yml`), install the arm64 cross C library on the x86 side so
`CC_CAN_LINK` matches (this PR does that), and keep pahole identical. Then
repeat this comparison.

## 7. Runner options and cost

The proposal under review (persistent arm64 box): Netcup RS 4000 ARM G11
(about 35 EUR/month), Hetzner CAX41 (about 55 EUR/month, shared), Hetzner
RX170/RX220 Ampere Altra bare metal (80 cores / 128 GB, about 110-180
EUR/month), Graviton spot with a persistent cache; plus tmpfs build dirs,
build-once, mold, sccache, no LTO/debuginfo off release, pre-warmed chroots, a
local Attic/nix-serve cache, several workers per box. Prices are the proposal's,
not re-checked here.

What the data says:

- **Provenance decides, not hardware.** Release jobs attest and consumers verify
  with `--deny-self-hosted-runners` (eight call sites in fedora-aurora alone). A
  persistent box we run is a self-hosted runner: its output fails those checks
  by design. It can (a) build unsigned check artifacts only, or (b) host
  ephemeral per-job VMs from a golden image in a restricted runner group, for
  `main` only, and we accept self-hosted provenance for that channel. (a) is
  free to adopt; (b) is a policy change for Ryan. A persistent box that keeps
  build state between jobs (warm chroots, shared ccache) is exactly what the
  ephemeral-VM design avoids; it suits checks, not releases.
- **Build-once beats faster hardware.** It removes 3 of 4 kernel builds and,
  with Fedora 44/45 sharing where the ABI allows, part of the Mesa builds,
  on any runner type.
- **Nightly is a published channel.** Its flags must match stable's. Keep
  debuginfo where packages ship it. mold and sccache are fine (they do not
  change output semantics; sccache needs the same per-trust-level cache split
  as ccache).
- **Ubicloud arm64 is live** and attests like any GitHub-hosted-style runner
  (JIT, repo level, Default group). `standard-30-arm`: 30 vCPU / 90 GB / 400 GB,
  $0.01875 per minute ($1.13 per hour) per Ubicloud's pricing page. It removes
  the arm64 queue (the canary started in about 1.5 min) and the 8-vCPU ceiling.

Projection per source commit (kernel and Mesa only; wall time of the longest
build, cost of all builds). Measured today: the first row and the x86 figure
in section 6. Projections assume the compile phase scales with cores (it did
not saturate I/O at 8 threads on ci-8700k) plus about 5 minutes of serial
vmlinux link, BTF and kallsyms, and about 5 minutes of setup and packaging:

| Option | Kernel wall | Mesa wall (Fedora) | Builds per commit | Compute cost | Provenance |
| --- | --- | --- | --- | --- | --- |
| Today: Namespace 8x16, per distro | 55-80 min | 130-160 min | 4 kernel + 3 Mesa | Namespace minutes (about 590 min per commit) | attested, accepted |
| Ubicloud 30-arm, per distro | about 25-30 min (projected) | about 40-45 min (projected) | 4 + 3 | about 220 runner-min, about $4.20 per commit | attested, accepted |
| Ubicloud 30-arm + build-once kernel | about 25-30 min | about 40-45 min | 1 + 3 | about 140 runner-min, about $2.60 per commit | attested, accepted |
| x86 cross, buildbox slot (4 vCPU VM) | about 2-2.5 h cold (projected from 69 min at 8 threads) | not yet | +1 check | 0 (owned) | check only |
| x86 cross, 2970WX (24c/48t, dedicated disk) | about 25-30 min cold (projected) | not yet | +1 check | 0 (owned, power) | check only until phase 3 |
| Persistent Hetzner RX170 (80 c Altra) | about the Ubicloud figure | about the Ubicloud figure | any | 110-180 EUR/month flat | self-hosted: needs ephemeral VMs + policy change for releases |
| Dj's gcp-axion pool (group 6, offline now) | about 20 min (reported) | ? | any | Cloud credit | self-hosted |

Overnight budget check: at about $4.20 per commit for every kernel and Mesa
build, $60 covers about 14 commits that touch both; with the kernel built once,
about 23. Only commits that change the kernel or Mesa trigger those builds.

Recommendation: **Ubicloud `standard-30-arm` for the heavy arm64 builds now,
plus build-once for the kernel (phase 1b) as the next PR.** Both keep today's
attestation path, so nothing about signing changes. Keep x86 cross builds
(this PR, then the 2970WX) as fast unsigned checks and as the reproducibility
oracle that phase 3 needs. Buy hardware only if Ubicloud spend passes the
price of an RX170 (about 160 hours of 30-arm per month) and Ryan accepts
self-hosted provenance for that channel.

## 8. Org changes needed for phase 1

- Pin the new workflow in runner group 4 (`aurora-buildbox-linux`,
  `restricted_to_workflows=true`); otherwise its jobs stay queued. Command in
  the pull request description.
- Optional, later: a dedicated label and bigger slot (ci-8700k or the 2970WX)
  before `AURORA_XBUILD=on`.
- Create the `xbuild` label in aurora-silicon/linux.
