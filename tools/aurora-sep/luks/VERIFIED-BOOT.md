# Native SEP Verified-Boot LUKS2 Autounlock

`aurora-sep-luks` binds LUKS2 unlock keyslots (both **FileVault SEP ANS**
`aurora_sep_ans-xts-plain64` volumes and standard **Software LUKS2**
`aes-xts-plain64` volumes) directly to the Mac's native Apple Secure Enclave
(SEP) verified-boot chain and hardware identity — with **zero TPM2 quote
emulation** and **zero dependency on any fTPM or hypervisor TPM**.

## Architecture: Native SEP Only

```
Aura Stage 1 -> Stage 2 (SEP CSR measured boot, locked) -> U-Boot -> Linux
  |                                                                    |
  +--> /chosen/aurora,sep-handoff (AURMBL01 log + locked CSR digest) --+
  +--> /chosen/aurora,boot-security (stage1 enforcing verdict) --------+
                                                                       |
Apple SEP Silicon (apple_sep.ko, read-only in initrd, 0 xART writes)   |
  +--> Machine ref-key (ECIES / oecd, UID-bound to this Mac)           |
  +--> LocalPolicy nonce digest (pnon) & OS install UUID (os_uuid)     |
                                                                       v
                          /dev/sep-attest (ABI v1)
               ATTEST_POLICY_{INFO,SEAL,UNSEAL}_CMD (ioctls 4..6)
                                    |
                                    v
                       aurora-sep-luks (LUKS2 header)
           "aurora-sep-verified" token -> 256-bit keyslot unlock
             |                                         |
             +--> FileVault SEP ANS (dm-inlinecrypt)   +--> SW LUKS2 (dm-crypt)
```

### How sealing and fail-closed unseal work

1. **Enrollment (`aurora-sep-luks enroll`):**
   - Reads the kernel-verified Aura SEP measured-boot state via
     `ATTEST_POLICY_INFO_CMD` and `ATTEST_MBL_READ_CMD`.
   - Computes the canonical 48-byte SHA-384 policy digest over the selected
     native SEP banks (`AURMBL01` event types `1..=9`, locked CSR digest,
     `pnon` LocalPolicy nonce digest, and SEP OS install UUID).
   - Calls `ATTEST_POLICY_SEAL_CMD` (`SEP_POLICY_FLAG_GEN_RANDOM`), which
     generates 32 random bytes, packs them into an authenticated `AURSEPP1`
     envelope carrying `(policy_flags, bank_mask, policy_digest, os_uuid,
     pin_salt, pin_tag, secret)`, and ECIES-encrypts the envelope under this
     Mac's SEP machine reference key (`oecd`).
   - Encodes the 32-byte secret as a 64-character hex passphrase (256 bits of
     entropy), adds a dedicated LUKS2 keyslot, and stores the sealed envelope
     and policy metadata in an `"aurora-sep-verified"` LUKS2 token.

2. **Boot-time unseal (`aurora-sep-luks open` / initramfs):**
   - Reads `"aurora-sep-verified"` tokens from the LUKS2 header and submits
     each sealed envelope to `ATTEST_POLICY_UNSEAL_CMD`.
   - The kernel decrypts the envelope inside the SEP silicon using the
     machine reference key. Unsealing works **read-only inside the initramfs**
     (`keystore_only=1|2`) with **zero xART writes**.
   - Before releasing the 32-byte secret, the kernel checks every sealed
     invariant and fails closed on any mismatch:
     - Aura SEP handoff is active and its CSR is **locked** (`-ENODATA` / `-EACCES`).
     - If `SEP_POLICY_FLAG_REQUIRE_ENFORCING` was sealed, the boot chain must
       be verified & enforcing (`-EACCES`).
     - If `SEP_POLICY_BANK_OS_UUID` was sealed, the live OS install UUID must
       match in constant time (`-ENOKEY` / `-EXDEV`).
     - The canonical SHA-384 policy digest recomputed from the **live** kernel
       MBL, locked CSR, `pnon`, and `os_uuid` must match the sealed digest in
       constant time (`-EKEYREJECTED`).
     - If `SEP_POLICY_FLAG_PIN_AUTH` was sealed, the PBKDF2-HMAC-SHA256 PIN
       authentication tag must match in constant time (`-ENOANO` if omitted,
       `-EACCES` if wrong).
   - If the policy matches, the LUKS2 keyslot opens automatically (zero prompt
     when no PIN is required; single `"SEP Policy PIN: "` prompt when PIN-gated).
   - If any check fails, `aurora-sep-luks open` prints the exact reason and
     falls back cleanly to passphrase / recovery-key entry (or exits with code
     `4` when `--no-fallback` is passed).

## Native SEP Banks & Safe Non-Quote TPM2 Translations

Every disk-encryption primitive that maps faithfully onto native Apple SEP
hardware is supported. Convenience `--pcrs LIST` syntax translates **only**
safe, non-quote TPM2 PCR indices whose measurements are genuinely captured by
Aura's SEP CSR handoff and SEP LocalPolicy:

| Safe TPM2 PCR | Native SEP Bank(s) | Measurement Source |
| --- | --- | --- |
| `0` | `stage1`, `stage2` | Aura Stage 1 info + Stage 2 binary (`AURMBL01` types 1, 2) |
| `2` | `uboot` | U-Boot payload (`AURMBL01` type 3) |
| `4` | `kernel`, `uki` | Linux kernel image & UKI (`AURMBL01` types 5, 9) |
| `7` | `secboot` (+ `local-policy` when `pnon` present) | Verified-boot policy + SEP LocalPolicy nonce digest (`AURMBL01` type 8 + `pnon`) |
| `9` | `dtb`, `initramfs` | Device tree blob & initramfs (`AURMBL01` types 4, 6) |
| `12` | `cmdline` | Kernel command line (`AURMBL01` type 7) |
| *(native only)* | `csr` (`csr-final`) | Locked Aura SEP CSR chain digest (all MBL events in order) |
| *(native only)* | `os-uuid` | SEP per-OS installation UUID (`xarm`) |

Additional safe non-quote TPM2 disk-unlock primitives mapped onto native SEP:

| TPM2 / `systemd-cryptenroll` Concept | Native SEP Equivalent |
| --- | --- |
| `--tpm2-device=auto` | `aurora-sep-luks enroll DEVICE` (SEP machine ref-key `oecd` + `AURMBL01`) |
| `--tpm2-pcrs=0+2+4+7+9+12` | `aurora-sep-luks enroll --pcrs 0+2+4+7+9+12 DEVICE` (or `--banks ...`) |
| `--tpm2-with-pin=yes` | `aurora-sep-luks enroll --pin DEVICE` (or `--pin-file FILE`) |
| `--recovery-key` | `aurora-sep-luks recovery-key DEVICE` (or `enroll --recovery-key`) |
| Pre-sealing kernel updates (pcrlock / predicted PCRs) | `aurora-sep-luks reseal --predict-kernel ... --predict-initramfs ... --predict-dtb ... --predict-cmdline ... DEVICE` |
| Cleaning stale slots after reboot | `aurora-sep-luks reseal --prune-stale DEVICE` |
| Enforcing Secure Boot policy | `--require-enforcing` (`/chosen/aurora,boot-security` `stage1` `enforce`/`verified`) |

### Explicitly Excluded (NOT Implemented or Emulated)

The following TPM2 features are **deliberately excluded** — never emulated,
never faked in software, and never exposed through `/dev/tpm0`:

- **`TPM2_Quote` / `TPM2_Certify` / EK & AIK attestation quotes:** Apple SEP
  does not speak TCG TPM2 quote wire formats or issue TCG EK/AIK certificates.
  For real hardware remote attestation, use the native `/dev/sep-attest`
  primitives directly: **`ATTEST_OSKA_DAK_CMD`** (Apple SEP DAK-signed
  attestation of the machine reference key with caller freshness salt) together
  with **`ATTEST_MBL_READ_CMD`** (the locked `AURMBL01` boot log).
- **Unmapped TPM2 PCRs** (`1`, `3`, `5`, `6`, `8`, `10`, `11`, `13..23`):
  rejected with `EINVAL` rather than hashing synthetic zero/dummy PCRs.
- **Software-faked TPM NV monotonic counters / anti-rollback indexes:** not
  synthesized in kernel or userspace storage.
- **Emulated `/dev/tpm0` / `/dev/tpmrm0` or GL2 fTPM:** zero dependency on GL2
  or hypervisor TPM emulation.

## Usage

### Inspect native SEP policy state

```sh
sudo aurora-sep-luks policy-status
sudo aurora-sep-luks policy-status /dev/nvme0n1p7
```

### Enroll a volume (ANS or Software LUKS2)

```sh
# Default native SEP policy (full boot chain + os-uuid + local-policy when available)
# and also generate an offline 256-bit recovery key:
sudo aurora-sep-luks enroll --require-enforcing --recovery-key /dev/nvme0n1p7

# Using safe non-quote TPM2 PCR aliases:
sudo aurora-sep-luks enroll --pcrs 0+2+4+7+9+12 --require-enforcing /dev/nvme0n1p7

# Adding a knowledge factor (PIN + measured-boot policy):
sudo aurora-sep-luks enroll --banks default,local-policy --pin /dev/nvme0n1p7
```

### Open a volume

```sh
# Automatic verified-boot unlock (falls back to passphrase/recovery key on mismatch):
sudo aurora-sep-luks open /dev/nvme0n1p7 root

# Strict fail-closed check (exit code 4 if boot measurements do not match):
sudo aurora-sep-luks open --no-fallback --test /dev/nvme0n1p7
```

### Kernel / initramfs upgrade workflow (`reseal`)

Before rebooting into a newly installed kernel/initramfs/DTB/cmdline, pre-seal
a new token alongside the currently active one:

```sh
sudo aurora-sep-luks reseal \
  --predict-kernel /boot/vmlinuz-new \
  --predict-initramfs /boot/initramfs-new.img \
  --predict-dtb /boot/dtbs/new/apple.dtb \
  --predict-cmdline "$(cat /proc/cmdline)" \
  /dev/nvme0n1p7
```

Both the old boot and the new boot now unlock automatically. After rebooting
into the new kernel and confirming it works, prune stale tokens from previous
boots:

```sh
sudo aurora-sep-luks reseal --prune-stale /dev/nvme0n1p7
```

### Recovery keys and unenrollment

```sh
# Generate a standalone 256-bit recovery key (works at Passphrase: prompt or --key-file):
sudo aurora-sep-luks recovery-key /dev/nvme0n1p7

# Remove a single token or all SEP verified-boot tokens (never removes the last keyslot):
sudo aurora-sep-luks unenroll --token 1 /dev/nvme0n1p7
sudo aurora-sep-luks unenroll --all /dev/nvme0n1p7
```

### Initramfs root autounlock

Install the dracut / mkinitcpio hooks (`sudo make install install-initrd`) and
pass on the kernel command line:

- **FileVault SEP ANS root:** `aurora.sep.ans.uuid=<UUID> aurora.sep.ans.name=root`
- **Software LUKS2 root with SEP verified-boot unlock:** `aurora.sep.luks.uuid=<UUID> aurora.sep.luks.name=root`

Both hooks load `apple_sep` and attempt native SEP verified-boot autounlock
first, falling back to interactive TTY or `systemd-ask-password` passphrase /
recovery-key entry if the boot chain changed.

## Threat Model & Security Boundaries

What this protects against:

- **Offline disk theft / foreign-Mac attacks:** The sealed `AURSEPP1` envelope
  is encrypted under this Mac's SEP machine reference key (`oecd`, derived from
  Apple silicon UID). Moving the disk or LUKS2 header to another machine cannot
  decrypt the sealed envelope (and for ANS volumes, the storage key itself
  cannot be unwrapped on another Mac even with the passphrase).
- **Evil-maid boot-chain tampering:** Replacing Stage 2, U-Boot, DTB, kernel,
  initramfs, UKI, kernel command line, LocalPolicy (`pnon`), or booting an
  unverified/unlocked chain causes the kernel's policy digest or lock check to
  mismatch and refuse unsealing.
- **Cross-OS-install replay:** Binding `os-uuid` prevents another Linux
  installation on the same Mac from unsealing this installation's tokens
  (`-EXDEV`).
- **Two-factor local presence (`--pin`):** Adding `--pin` requires both an
  intact measured boot chain AND the user's PIN before releasing the keyslot
  secret.

Honest boundary (what kernel-enforced policy sealing relies on):

- Unlike a discrete TPM2 chip that checks PCR registers inside the TPM silicon
  itself, Apple's SEP hardware does not evaluate arbitrary Linux PCR policies
  inside `oecd`. Instead, the SEP silicon enforces **machine UID binding** (via
  `oecd` decryption) and **immutable boot-time CSR locking** (via Aura Stage 2's
  locked SKS CSR), while the **verified Linux kernel** enforces the `AURMBL01` /
  `pnon` / `os_uuid` / PIN policy comparison before releasing the plaintext
  keyslot secret to userspace.
- Security therefore rests on the **enforcing verified-boot chain** (`Stage 1`
  -> `Stage 2` -> `U-Boot` -> signed kernel + initramfs, verified by
  `--require-enforcing`) and kernel integrity lockdown: an attacker who boots an
  unsigned/attacker-controlled kernel is blocked by Stage 1/2 signature
  enforcement (or, under audit/permissive policy, cannot be stopped by kernel
  checks alone — which is why `--require-enforcing` and/or `--pin` should be
  used for high-assurance deployments).
- Always keep an offline **recovery key** (`aurora-sep-luks recovery-key`) or
  strong passphrase enrolled so a firmware, LocalPolicy, or bootloader update
  never locks you out of your data.
