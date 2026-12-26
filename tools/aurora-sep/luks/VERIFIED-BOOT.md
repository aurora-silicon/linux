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
         ATTEST_POLICY_{INFO,SEAL,UNSEAL,LOCK_UNSEAL,UNSEAL_STATE}_CMD (ioctls 4..8)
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
   - Adds a dedicated LUKS2 slot and stores an `"aurora-sep-verified"` token.
     Without a PIN, the passphrase is the hex-encoded 32-byte secret. With
     a PIN, userspace derives the passphrase as described below.

2. **Boot-time unseal (`aurora-sep-luks open` / initramfs):**
   - Reads `"aurora-sep-verified"` tokens from the LUKS2 header and submits
     each sealed envelope to `ATTEST_POLICY_UNSEAL_CMD`.
   - The kernel decrypts the envelope inside the SEP silicon using the
     machine reference key. Unsealing works **read-only inside the initramfs**
     (`keystore_only=1|2`) with **zero xART writes**.
   - Before releasing the 32-byte secret, the kernel checks every sealed
     invariant and fails closed on any mismatch:
     - The one-way per-boot unseal latch is still open (`-EKEYREVOKED` once
       latched).
     - Aura SEP handoff is active and its CSR is **locked** (`-ENODATA` / `-EACCES`).
     - If `SEP_POLICY_FLAG_REQUIRE_ENFORCING` was sealed, the boot chain must
       be verified & enforcing (`-EACCES`).
     - If `SEP_POLICY_BANK_OS_UUID` was sealed, the live OS install UUID must
       match in constant time (`-ENOKEY` / `-EXDEV`).
     - The canonical SHA-384 policy digest recomputed from the **live** kernel
       MBL, locked CSR, `pnon`, and `os_uuid` must match the sealed digest in
       constant time (`-EKEYREJECTED`).
     - If `SEP_POLICY_FLAG_PIN_AUTH` was sealed, the PIN authentication
       tag must match in constant time (`-ENOANO` if omitted,
       `-EACCES` if wrong).
   - Userspace constructs the same slot passphrase as at enrollment, using
     the PIN from the terminal or `--pin-file` for a PIN-protected token.
   - If any check fails, `aurora-sep-luks open` prints the exact reason and
     falls back cleanly to passphrase / recovery-key entry (or exits with code
     `4` when `--no-fallback` is passed).
   - Immediately after unlocking the root volume (or falling back to
     passphrase), and before any interactive emergency shell or failing exit,
     both initramfs hooks call `aurora-sep-luks lock-unseal`
     (`ATTEST_POLICY_LOCK_UNSEAL_CMD`). Once engaged, the kernel refuses all
     further `ATTEST_POLICY_UNSEAL_CMD` requests (`-EKEYREVOKED`) until the
     next reboot; neither an initramfs shell nor any later userspace process
     can unseal the disk secret again.
   - Automatic policy-token unlock is restricted strictly to `open`, `enroll`,
     and `reseal` (while the per-boot latch is open). Conversions (`migrate`,
     `enable-root`, `disable-root`, `stage-exec`) and `recovery-key` never
     auto-unlock via SEP policy tokens and always require a passphrase,
     recovery key, or `--key-file`.

## What Stage 2 measured

Check `aurora-sep-luks policy-status` before enrolling. The `banks` line lists
what the kernel has, and the event names identify the inputs to the locked
`AURMBL01` log. A token marked `MATCH` matches the selected measurements.
It says nothing about files loaded after the log was locked or whether the
user knows a required PIN.

* **Direct boot.** When Stage 2 loads and measures Linux directly, its
  kernel event covers the bytes that Stage 2 measured. The initramfs and
  command line each need their own event to be covered independently. On
  a direct UKI boot, a measured `uki` covers the contents of that image.
  An external initrd or command-line override is outside that measurement.
* **U-Boot handoff.** A common log contains `dtb`, `kernel`, `prev-stage-0`,
  `stage1-info` and `secboot-policy`. In this boot path the payload named
  `kernel` is **U-Boot**. Stage 2 locks the log before U-Boot loads Linux.
  Changes to the later Linux kernel, initramfs and command line can leave
  the entire log unchanged. Adding `csr` or requiring enforcement cannot
  extend the log past that point. Verify those later stages separately.

Without a bank list, enrollment selects the available boot events, OS UUID
and LocalPolicy digest, warning about omitted banks. The `default` alias
selects available boot events and OS UUID. Explicit banks, including names
combined with `default`, `boot`, `all`, translated PCRs and inherited banks,
must be present. A missing bank aborts the request before a keyslot is added.
The kernel also rejects missing banks on live seal, predicted seal and
unseal. A selected event bank must contain at least one event.

## PIN-protected slots

The optional PIN is part of the LUKS passphrase derivation. For version 2
PIN tokens the tool uses a fresh 16-byte salt per token and a 32-byte
PBKDF2-HMAC-SHA256 key. The following domains include a terminating zero
byte. The token salt is distinct from the kernel's internal tag salt.

```
K = PBKDF2-HMAC-SHA256(PIN, token.pin_salt, token.pin_iterations, 32)
pin_auth = HMAC-SHA256(K, "AURORA-SEP-LUKS-PIN-AUTH-V2\0")
passphrase = hex(HMAC-SHA256(K, "AURORA-SEP-LUKS-KEYSLOT-V2\0" || secret))
```

Only `pin_auth` goes to the policy ioctl. The kernel checks its tag to
report a missing or incorrect PIN. Userspace needs both `K` and the unsealed
secret to open the slot. A decrypted envelope alone does not supply the
passphrase. The PIN still needs sufficient entropy because a party with
the decrypted envelope can check guesses offline. A compromised running
kernel can also capture credentials entered into it.

**Upgrading from an earlier development build.** Version 1 PIN tokens used
the raw secret as the slot passphrase. This tool refuses them. Before
upgrading, verify a recovery key or passphrase. Rebuild the initramfs with
the new binary, enroll a fresh PIN token using that recovery credential,
test it and remove the obsolete token and slot with `unenroll --token ID`.
Version 1 tokens without a PIN retain their original format. Each token
authorizes a separate keyslot, so adding a PIN token leaves any other
PIN-free unlock routes in place.

## Native SEP banks and safe non-quote TPM2 translations

The `--pcrs LIST` aliases select the following native measurements. They
require every listed bank for the specified PCR, except optional `pnon`.

| Safe TPM2 PCR | Native SEP Bank(s) | Measurement Source |
| --- | --- | --- |
| `0` | `stage1`, `stage2` | Aura Stage 1 info + Stage 2 binary (`AURMBL01` types 1, 2) |
| `2` | `uboot` | U-Boot payload (`AURMBL01` type 3) |
| `4` | `kernel`, `uki` | Stage 2 payload (possibly U-Boot) and UKI (`AURMBL01` types 5, 9) |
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
# Enroll the available defaults and generate an offline recovery key
sudo aurora-sep-luks enroll --require-enforcing --recovery-key /dev/nvme0n1p7

# Use these aliases only if all the mapped events are present
sudo aurora-sep-luks enroll --pcrs 0+2+4+7+9+12 --require-enforcing /dev/nvme0n1p7

# Alternatively, create a PIN-protected slot and require LocalPolicy
sudo aurora-sep-luks enroll --banks default,local-policy --pin /dev/nvme0n1p7
```

### Open a volume

```sh
# Automatic verified-boot unlock (falls back to passphrase/recovery key on mismatch):
sudo aurora-sep-luks open /dev/nvme0n1p7 root

# Strict fail-closed check (exit code 4 if boot measurements do not match or latch is locked):
sudo aurora-sep-luks open --no-fallback --test /dev/nvme0n1p7

# Latch policy unseal off for the rest of this boot (called automatically by initrd hooks):
sudo aurora-sep-luks lock-unseal
```

`enroll`, `reseal`, `unenroll`, `recovery-key`, `policy-status DEVICE`, and
`open --test` open the block device without `O_EXCL` so they work directly on
a live mapped root partition.

### Kernel / initramfs upgrade workflow (`reseal`)

`reseal` adds a token (with a monotonic `generation` counter so slot reuse
after `--prune-stale` never reverts to an older token) and inherits the
previous policy's PIN requirement and enforcement even when changing the bank
list. On a booted system where the initramfs has already engaged the one-way
unseal latch (`aurora-sep-luks lock-unseal`), `reseal` prompts for a LUKS
passphrase, recovery key, or `--key-file` (and still requires a PIN via
`--pin-file` or terminal prompt unless `--drop-pin` is passed). While the
latch is still open, `reseal` on a PIN token verifies the current PIN against
the inherited slot and refuses recovery-passphrase substitution. If the
inherited token no longer matches, use `enroll --pin` with a recovery
credential to make a new policy.

To intentionally add a PIN-free slot, use
`reseal --drop-pin --key-file FILE DEVICE` with a current LUKS passphrase.
This explicit option conflicts with `--pin` and `--pin-file`. Older tokens
remain valid until removed.

Each prediction replaces a single existing event covered by the policy
directly or through `csr`. The boot must measure the same bytes, with the
same event name, order and verdict on the next boot. A generic `kernel`
event cannot distinguish Linux from U-Boot. The tool refuses Linux
predictions for ambiguous payloads. It recognizes direct kernel events
named `esp-kernel`, `linux`, `vmlinuz` or `vmlinuz-*`. Use `--predict-uki`
when Stage 2 measures a UKI, and only predict components Stage 2 measures.

For a direct Linux boot with all four measurements, pre-seal before rebooting.

```sh
sudo aurora-sep-luks reseal \
  --predict-kernel /boot/vmlinuz-new \
  --predict-initramfs /boot/initramfs-new.img \
  --predict-dtb /boot/dtbs/new/apple.dtb \
  --predict-cmdline "$(cat /proc/cmdline)" \
  /dev/nvme0n1p7
```

The original token remains available on the old boot. After rebooting, check
the new token with `policy-status /dev/nvme0n1p7` (`status=MATCH`) before
pruning stale tokens (pass `--key-file` or answer the passphrase prompt once
the boot unseal latch is engaged).

```sh
sudo aurora-sep-luks reseal --prune-stale /dev/nvme0n1p7
```

### Recovery keys and unenrollment

```sh
# Generate a standalone 256-bit recovery key (works at Passphrase: prompt or --key-file):
sudo aurora-sep-luks recovery-key /dev/nvme0n1p7
# Redirecting stdout omits the trailing newline so --key-file works directly:
sudo aurora-sep-luks recovery-key /dev/nvme0n1p7 > recovery.key

# Remove a single token or all SEP verified-boot tokens (never removes the last keyslot):
sudo aurora-sep-luks unenroll --token 1 /dev/nvme0n1p7
sudo aurora-sep-luks unenroll --all /dev/nvme0n1p7
```

After `unenroll --all`, `aurora-sep-luks open` (including initramfs hooks with
`aurora.sep.luks.uuid=`) still opens a software LUKS2 root via passphrase or
recovery-key fallback.

### Initramfs root autounlock

Install the dracut / mkinitcpio hooks (`sudo make install install-initrd`) and
pass on the kernel command line:

- **FileVault SEP ANS root:** `aurora.sep.ans.uuid=<UUID> aurora.sep.ans.name=root`
- **Software LUKS2 root with SEP verified-boot unlock:** `aurora.sep.luks.uuid=<UUID> aurora.sep.luks.name=root`

Both hooks bundle the Mac's read-only SEP key store copies (`0600`) and
`64-aurora-sep-store.rules`, override dracut's default `omit_drivers` for
`apple_sep` only when the target kernel supports `keystore_only`, wait for
`/dev/disk/by-id/aurora-sep-store`, and load `apple_sep` strictly with
`keystore_only=1` (and only when an encrypted root or staged conversion needs
it) so Touch ID attach on the real root is preserved and zero xART writes
occur in initrd. On dracut, `aurora-sep-luks.service` runs before
`dracut-initqueue.service` with `TimeoutStartSec=infinity` and `KeyringMode=shared`,
and when Plymouth is active it uses `aurora-sep-luks open --no-fallback --no-prompt`
with `systemd-ask-password` for SEP Policy PIN and passphrase/recovery prompts
so nothing blocks behind a graphical splash. Both hooks call
`aurora-sep-luks lock-unseal` right after unlocking (or falling back to
passphrase) and before any emergency shell or failing exit. Rebuild the
initramfs after upgrading the tool or re-provisioning `/var/lib/aurora-sep-*.bin`.
Keep the PIN out of the image and the kernel command line. Use a terminal or
Plymouth prompt for PIN entry and retain a passphrase or recovery key for fallback.

## Threat model and security boundaries

The machine reference key binds the envelope to the Mac. The SEP does
not evaluate the Linux policy inside `oecd`. A trusted kernel checks the
locked handoff, selected measurements and any requested OS UUID, enforcing
verdict and PIN tag. `--require-enforcing` requires a verified boot-security
record with a verified, enforcing Stage 1 entry. That flag cannot establish
the integrity of Linux or the initramfs loaded later by U-Boot.

Use a boot chain that verifies every stage through the kernel and initramfs.
An untrusted kernel can skip software policy checks. With a PIN-protected
slot, obtaining the envelope plaintext alone still leaves the PIN-derived
key missing. Only enter the PIN in a trusted boot environment.

Keep a tested offline recovery key or strong passphrase. Firmware, boot
component or LocalPolicy changes can invalidate a policy. ANS storage
encryption also depends on the original Mac's hardware.
