# aurora-sep-luks

LUKS2 volumes that the Mac's storage controller (ANS) encrypts inline, with a
key that never leaves the Secure Enclave.

**Experimental: verified across cold reboot on MacBook Neo (J700, T8140).**
What is proven, and what remains untested on other Mac models, is under
[Hardware status](#hardware-status). The kernel driver
(`CONFIG_APPLE_SEP_ANS_VOLUME=m`) is built as an inert module in the shared
Apple configs (nothing runs until root opens `/dev/apple-sep-ans`), while
`format` still requires `--experimental` until suspend survival and additional
Mac models are validated. Use disposable partitions and keep off-device
backups.

## How it works

A LUKS2 header protects a 32-byte random *secret*. Its keyslots are ordinary
ones, so `cryptsetup` and `systemd-cryptenroll` add, change and remove
passphrases, recovery keys, FIDO2 and other tokens as for any LUKS2 volume.

The secret does not encrypt the data. It opens a *record* that the Secure
Enclave made, which holds the volume's key wrapped for this one Mac:

1. `aurora-sep-luks open` gets the secret from a keyslot and passes it to
   `/dev/apple-sep-ans` with the record from the header.
2. The kernel checks that they belong together, and has the enclave open the
   record. The enclave checks the secret itself, and answers with the key
   wrapped for the storage controller. That is good until the next boot.
3. The kernel puts the wrapped key into a logon key of the calling thread's own
   keyring, loads a `dm-inlinecrypt` table with it, and revokes the logon key.
   The loaded table keeps a copy until the mapping is removed.

Userspace never sees a key: neither the AES key, which stays in the hardware,
nor its wrapped form. A disk moved to another Mac cannot be opened, not even
with the passphrase.

## Use

```sh
make && sudo make install       # needs libcryptsetup, json-c, libblkid, libdevmapper, libcrypto
sudo aurora-sep-luks format --experimental /dev/nvme0n1p7
sudo aurora-sep-luks open /dev/nvme0n1p7 home
sudo mkfs.btrfs /dev/mapper/home
sudo aurora-sep-luks close home
```

`aurora-sep-luks help` lists the options. Keyslots, with the usual tools:

```sh
sudo cryptsetup luksAddKey /dev/nvme0n1p7
sudo cryptsetup luksChangeKey /dev/nvme0n1p7
sudo systemd-cryptenroll --recovery-key /dev/nvme0n1p7
sudo systemd-cryptenroll --fido2-device=auto /dev/nvme0n1p7
```

Know before use:

- **Only this Mac opens it.** Neither the recovery key nor a header backup helps
  on another Mac, or after this one is erased or restored through DFU. Keep
  backups of the data.
- `format` takes only a partition, and only one whose type it can read from the
  GPT. It always refuses Apple's partitions and anything that begins like an APFS
  container, damaged or not; if nothing needs that any more, clear the first
  block yourself. It overwrites other data only with `--wipe`.
- No hibernation while a volume is open. The wrapped key dies with the restart,
  and the restored kernel could not get a new one, so `dm-inlinecrypt` makes
  hibernation fail with `EBUSY` and says so in the kernel log. Close the volumes
  first. With `/` or swap on one, there is no hibernation.
- Whether a volume survives suspend is not known.
- Keep a header backup too, for this Mac:
  `cryptsetup luksHeaderBackup /dev/nvme0n1p7 --header-backup-file FILE`.
- `cryptsetup open` fails on FileVault SEP ANS volumes because dm-crypt does
  not have the `aurora_sep_ans-xts-plain64` cipher. For root volumes, install
  the included dracut or mkinitcpio hook (`make install-initrd`) and pass
  `aurora.sep.ans.uuid=<UUID> aurora.sep.ans.name=<NAME>` (configured
  automatically by `enable-root`).
- Do not run `cryptsetup reencrypt` directly on ANS volumes. It cannot read
  the data and leaves it as it is, but with `--cipher` it first marks the
  header, and with `--decrypt` it overwrites it. Use `aurora-sep-luks migrate`
  and `aurora-sep-luks disable-root` instead. Changing a passphrase does not
  change the secret.
- As with every XTS volume, the data is encrypted but not authenticated.
- Each new key makes the enclave write records to its xART storage, which macOS
  shares. How to remove them is not known. On MacBook Neo (J700), `NEW_KEK`
  writes the shared roots, a new kind-3 record, and appends 71 bytes to one
  kind-4 policy record, while `NEW_VEK` touches zero pre-Linux records and
  post-cold-reboot `UNWRAP_VEK` performs zero xART writes. With `xart_guard=0`
  (the default on M1 Macs and MacBook Neo), key creation runs in one step. See
  [Making a volume key](../XART-SAFETY.md#making-a-volume-key-rewrites-a-pre-linux-record-2026-12).
- The kernel refuses to make a key, before the enclave starts:
  - while xART storage is read-only, and always in the initramfs (even with
    `apple_sep.keystore_only=2` and no guard);
  - with fewer than 16 free slots left in the storage;
  - when an opt-in or platform-enabled `xart_guard` is active at level 2, could
    not load its list, or has already refused a write since boot.

  `format` asks for the key when everything else that can fail has been tried.

## When no key is made

| The tool says | What happened |
| --- | --- |
| not allowed; needs root, and xart_guard must not block writes | The kernel did not ask the enclave. Nothing was written. (Usually non-root, `xart_guard=2`, an unloaded guard list, or a prior guard refusal.) |
| xart_guard, not the Secure Enclave, refused | An active `xart_guard=1` stopped the enclave from updating a pre-Linux kind-4 record. The kernel log names it: "refused to rewrite kind-4 record". `xart_guard_refusals` and `xarm_failures` in the driver's `diag` directory count it. The record is unchanged, but what the enclave wrote before stays, and each further attempt under `xart_guard=1` adds to it. |
| the Secure Enclave refused; see the kernel log | The enclave answered with an error, and the guard refused nothing. |

"Made on another Mac, or before a restore?" is only about opening a key that
exists already. If neither is so, look in the kernel log for a refusal by the
guard; the enclave may want to write then, too.

## Live / crash-safe migration and root encryption toggle

### Migrating between Software LUKS2 and FileVault SEP ANS

```sh
# Software LUKS2 (aes-xts-plain64) -> FileVault SEP ANS (inline NVMe hardware)
sudo aurora-sep-luks migrate --to-ans --experimental /dev/nvme0n1p7

# FileVault SEP ANS -> Software LUKS2 (portable across machines)
sudo aurora-sep-luks migrate --to-sw /dev/nvme0n1p7

# Inspect preconditions and journal layout without writing
sudo aurora-sep-luks migrate --to-ans --dry-run /dev/nvme0n1p7

# Resume after a power cut or interruption
sudo aurora-sep-luks migrate --resume /dev/nvme0n1p7
```

In-place migration uses ping-pong double-buffered 4 KiB SHA-256 checkpoints and
a ciphertext-only hotzone backup inside unused LUKS2 keyslot slack before
modifying each chunk in place. No plaintext volume key ever touches disk (the
target key is AES-256-GCM wrapped under the source key inside the checkpoint).
While migration is running, the header carries the mandatory requirement
`"aurora-migrate-in-progress"`, preventing accidental activation until
`migrate --resume` completes.

### Enabling or disabling encryption on an existing Btrfs root

```sh
# Encrypt an existing Btrfs root in FileVault SEP ANS mode (or --mode sw):
# On a live mounted root, shrinks Btrfs by -32M, pre-mints the SEP ANS header
# (while xART is writable), stages /boot/aurora-sep-luks/stage.conf, updates
# /etc/{crypttab,fstab,default/grub.d,kernel/cmdline}, and rebuilds initramfs.
sudo aurora-sep-luks enable-root --mode ans --experimental /dev/nvme0n1p7

# Offline execution on an unmounted Btrfs root partition:
sudo aurora-sep-luks enable-root --mode sw --offline /dev/nvme0n1p7

# Decrypt either an ANS or SW LUKS2 root back to plaintext Btrfs (with a
# persistent detached header on /boot for power-cut recovery) and resize max:
sudo aurora-sep-luks disable-root /dev/nvme0n1p7
```

Because `APPLE_SEP_ANS_CREATE` is refused inside the initramfs, live-staged
`enable-root --mode ans` mints the SEP volume key on the running OS and saves
the passphrase-protected LUKS2 header (`0600`) to `/boot/aurora-sep-luks/`.
During early boot, the dracut (`initrd/dracut/90aurora-sep-luks/`) or
mkinitcpio (`initrd/mkinitcpio/`) hook runs `aurora-sep-luks stage-exec`
before mounting `/sysroot`, automatically resuming if a previous boot was
interrupted by power loss. Use a persistent, separately mounted boot
filesystem with owner-only access to the headers (on FAT, mount with
`umask=0077`). The tool rejects tmpfs, ramfs and overlayfs. Pass the current
mount point as `--boot-dir` on each boot. Header names in `stage.conf` are
relative to that mount, including a custom staged `--header-file`. When
decrypting offline, keep the recovery header on separate persistent storage.

During decryption the tool masks Btrfs superblock signatures until every
ciphertext chunk is committed. It restores backup superblocks before the
primary and keeps a checkpoint for interrupted sector writes. A failed stage
stops the root mount. Correct the cause and retry `stage-exec` with the same
boot filesystem. Never mount a partially converted volume or run filesystem
repair on it.

Staged software encryption checks the LUKS UUID and encryption mode before
resuming. If a write was interrupted, it recovers the in-flight chunk first.
A failed recovery leaves the stage pending for another attempt.

For interrupted offline software encryption, keep the block device unmounted
and run `cryptsetup reencrypt --resume-only DEVICE`. If cryptsetup reports that
reencryption recovery is required, verify the device and UUID, run
`cryptsetup repair DEVICE`, then repeat `cryptsetup reencrypt --resume-only DEVICE`
if reencryption remains pending. Never restart encryption with `--encrypt`.
Regular files are test fixtures only.

On systems with `grubby`, live updates also change installed kernel entries.
A separate `--root-dir` edits the target's files without running the host
bootloader. Rebuild the target's initramfs and boot entries before booting it.

Install the initramfs hooks with:

```sh
sudo make install install-initrd
```

## Native SEP Verified-Boot Autounlock

Both FileVault SEP ANS volumes and standard Software LUKS2 volumes can enroll
a native Apple SEP measured-boot policy token (`"aurora-sep-verified"`) backed
by `/dev/sep-attest` (`ATTEST_POLICY_{INFO,SEAL,UNSEAL}_CMD`) — with zero GL2
fTPM dependency and zero emulated TPM2 quotes:

```sh
# Inspect live SEP measured-boot state and volume tokens
sudo aurora-sep-luks policy-status /dev/nvme0n1p7

# Enroll native SEP verified-boot autounlock + offline 256-bit recovery key
sudo aurora-sep-luks enroll --require-enforcing --recovery-key /dev/nvme0n1p7

# Safe non-quote TPM2 PCR aliases (0, 2, 4, 7, 9, 12) + optional PIN factor
sudo aurora-sep-luks enroll --pcrs 0+2+4+7+9+12 --pin /dev/nvme0n1p7

# Only on a direct Linux boot measuring both files, pre-seal the upgrade
sudo aurora-sep-luks reseal --predict-kernel /boot/vmlinuz-new \
    --predict-initramfs /boot/initramfs-new.img /dev/nvme0n1p7
sudo aurora-sep-luks reseal --prune-stale /dev/nvme0n1p7
```

Inspect the measured events first. On a U-Boot handoff the `kernel` event
may cover U-Boot alone. Later Linux, initramfs and command-line changes
can leave this log unchanged. Explicit banks must be present. Defaults
warn about omissions. A PIN-protected `reseal` requires the current PIN
unless you explicitly add a PIN-free slot with `--drop-pin`.

See [VERIFIED-BOOT.md](VERIFIED-BOOT.md) for the complete architecture,
safe non-quote TPM2-to-SEP translation matrix, explicit non-quote exclusions,
initramfs setup (`aurora.sep.ans.*` and `aurora.sep.luks.*`), and threat model.

## On-disk format

The header is LUKS2 with two additions.

Segment `0`, the only one, has a cipher of its own:

```json
{"type":"crypt","offset":"16777216","size":"dynamic","iv_tweak":"0","encryption":"aurora_sep_ans-xts-plain64","sector_size":4096}
```

This is AES-256-XTS by the storage controller. The name keeps other tools away:
cryptsetup passes it to dm-crypt, which refuses it. With `aes-xts-plain64` there,
cryptsetup would map the volume with the secret as its key. A segment type of its
own would be worse: cryptsetup 2.7 and later map every type they do not know as
`linear`, so that writes destroy the volume and reach the disk in the clear.

The data unit number, or IV, is the number of the 4096-byte sector within the
segment.

One token holds the record in Base64. It names no keyslot, because every one of
them leads to the same secret:

```json
{"type":"aurora-sep-ans","keyslots":[],"version":1,"key":"QVVSU0VBTlM..."}
```

`struct apple_sep_ans_record` in `include/uapi/linux/apple-sep-ans.h` describes
the record. It is not secret. Its HMAC, keyed with the secret, lets the kernel
refuse a wrong or damaged pair before the enclave sees it. The secret takes the
place of the LUKS2 volume key, so the header's digest checks it as usual.

## Tests

- `make check` runs the tool against a pretend kernel, without root.
- `tests/guest/run.sh KERNEL_BUILD WORK_DIR` runs the tool, the kernel driver
  and `dm-inlinecrypt` in a virtual machine, with a pretend enclave and disk.
  Hibernation goes as far as freezing tasks.
- The KUnit suite `apple-sep-ans-volume` tests the kernel's part.

None of them says anything about Apple's enclave or controller.

## Hardware status

The enclave operations are the driver's existing ones: `NEW_KEK` (0x42) and
`NEW_VEK` (0x40) make a pair, and `UNWRAP_VEK` (0x41) with option 2 opens it.

| | Seen on a Mac | Not seen yet |
| --- | --- | --- |
| Make a pair from a secret, and open it | MacBook Neo (J700), one step with default `xart_guard=0` | any other Mac |
| 64-byte wrapped key used for disk I/O | MacBook Neo (J700) with sealed LUKS2 + Btrfs + `dm-inlinecrypt` (and FileVault volumes) | any other Mac |
| Open the pair after a restart | MacBook Neo (J700), real cold reboot with recovery key and 0 xART writes | any other Mac |
| Refuse a wrong secret, a changed record | MacBook Neo (J700) wrong-passphrase LUKS2 refusal and kernel HMAC check | enclave-side altered-record probe on other Macs |
| What the enclave writes to its xART storage | MacBook Neo (J700): `NEW_KEK` writes shared roots, one new kind-3 record, and +71 B to one kind-4 record; `NEW_VEK` writes only shared roots and a new kind-3 record (0 pre-Linux records touched); cold-reboot `UNWRAP_VEK` performs 0 xART writes (2 read-only reads, 100% CRC valid) | any other Mac |
| Mapping survives suspend | no | all |

## Trying the enclave

`probe` answers the questions about the enclave without touching a disk. On
MacBook Neo (J700), one-step creation, real ANS I/O, and cold-reboot unlock have
already been verified under the default `xart_guard=0`. The guarded procedure
below is an **opt-in forensic trace** for qualifying a new or untested Mac model
before allowing the enclave's writes there.

See [Making a volume key](../XART-SAFETY.md#making-a-volume-key-rewrites-a-pre-linux-record-2026-12)
for the verified J700 xART trace. Under opt-in `apple_sep.xart_guard=1`, step 5
will intentionally refuse `NEW_KEK`'s `+71 B` kind-4 record update so you can
inspect the exact record and diff before deciding to proceed.

Before anything else:

- **FileVault must be off.** `fdesetup status` in macOS says so. The enclave may
  count what it refuses, over restarts too, and lock up after too much of it. How
  much, and whether that would also lock FileVault, is not known.
- Have backups of macOS and Linux that do not need this Mac, and a second Mac to
  restore it with.
- Do not touch the boot policy between the steps: no new Stage 1, no other boot
  object.
- Nobody may use Touch ID meanwhile: `sudo systemctl mask fprintd`. The Neo holds
  Linux records from before the guard kept its list. With the guard on, a match
  that rewrites one is refused, and the enclave stops answering until a restart.

**Stop at the first refusal, timeout or `FAIL`**: a `FAIL` line, "refused to" or
"got no reply" in the kernel log, or `xart_guard_refusals` above 0. Do not repeat
the command and do not restart. Save `dmesg` and a new listing first. Do not
write the copy of the gigalocker back; the enclave may not accept an old one.

1. As root, copy the iBoot container, which holds the gigalocker, and the
   driver's files, and list the records. All of this only reads the disk:

   ```sh
   mkdir -m 700 /root/ans-probe; cd /root/ans-probe
   cp LINUX/tools/aurora-sep/apfs-xart-inspect.py .
   cat > env <<'EOF'
   isc=$(lsblk -rno PATH,PARTLABEL /dev/nvme0n1 | awk '$2 == "iBootSystemContainer" { print $1 }')
   list() { python3 -I apfs-xart-inspect.py "$1" | sed 's/[][]//g; s/=(/=\n(/; s/), (/)\n(/g'; }
   EOF
   . ./env
   dd if=$isc of=iboot.img bs=1M iflag=direct && sync && cmp $isc iboot.img
   cp -a /var/lib/aurora-sep-*.bin /var/lib/fprint .
   list iboot.img | tee 1-records
   ```

   If `cmp` finds a difference, copy again. If the listing says `INCOMPLETE`,
   stop. Keep a copy of the directory on another computer.

2. Boot a kernel with `CONFIG_APPLE_SEP_ANS_VOLUME=m` and these parameters:
   `apple_sep.xart_guard=1 apple_sep.xarm_trace=1`.

3. As root, see that the guard works and that there is room:

   ```sh
   cd /root/ans-probe; . ./env
   grep . /sys/bus/platform/devices/*.sep/diag/xart_guard*
   dmesg | grep xART
   ```

   `xart_guard` must be 1, `xart_guard_list` `loaded` and `xart_guard_refusals`
   0. The log must say "writes ENABLED", and in "N slots, M live records" M must
   be far below N, which is about 170: stop with fewer than 100 free.

4. Do not arm an allowance, and do not turn the guard off instead.
   `aurora-sep-policy-change` with `--expect`, or with no arguments, lets the
   enclave rewrite a record that Linux did not make, which is what the guard is
   there to stop. `aurora-sep-policy-change --status` must show nothing armed.

5. Make one key. List the records right before and after, and compare:

   ```sh
   list $isc > 5-before
   aurora-sep-luks probe create key
   list $isc > 5-after
   dmesg | grep -E 'xarm|xART' > 5-dmesg
   diff 5-before 5-after
   ```

   Each record is a line: slot, kind, length, revision, checksum good. New ones
   may appear, and the two shared roots, kinds 1 and 2, may move to another slot
   with a new revision. If an unexpected line of kind 3 or 4 is gone, stop
   before running `check`:

   ```sh
   aurora-sep-luks probe check key
   ```

   `FAIL create` with "xart_guard, not the Secure Enclave, refused" means the
   guard did its work. `5-after` then has the new roots and perhaps a new record
   of kind 3, which stays, and every older line of kind 3 and 4 as before. Save
   the files, and restart once, normally, to see that the driver still starts the
   enclave and lists the records without a refusal or a malformed one. Then see
   that macOS starts, and that its password and Touch ID work.

6. Restart with the same kernel and parameters. Repeat step 3, then
   `aurora-sep-luks probe check key`. `PASS open` is what everything else waits
   for: the key opens after a restart. List the records once more, as `6-after`.

The next question is whether the enclave refuses wrong input. It is a separate
decision, for when step 6 has passed and its results have been looked at. Each
of these commands has the enclave refuse one thing, and stops at the first answer
that is not the expected one:

```sh
aurora-sep-luks probe refuse key                # one wrong secret
aurora-sep-luks probe altered key kek-middle    # one record changed; also kek-end,
                                                # vek-middle, vek-end
```

`refuse` is enough to know that the enclave checks the secret. Run `altered` only
if someone needs to know what else it checks. Afterwards, remove the kernel
parameters and `sudo systemctl unmask fprintd`.
