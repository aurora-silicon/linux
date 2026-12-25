# SPDX-License-Identifier: GPL-2.0-only
"""Comprehensive host tests for aurora-sep-luks migrate, enable-root, disable-root,
stage-exec, Btrfs integrity, and power-cut crash recovery."""

import ctypes
import hashlib
import hmac
import json
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "aurora-sep-luks-mock")
MIB = 1 << 20
DATA_AT = 16 * MIB
REDUCE_BYTES = 32 * MIB
MAP = struct.Struct("<129s3xIIIIIQQ32s")

_LIBCRYPTO = ctypes.CDLL("libcrypto.so.3")
_LIBCRYPTO.EVP_CIPHER_CTX_new.restype = ctypes.c_void_p
_LIBCRYPTO.EVP_CIPHER_CTX_free.argtypes = [ctypes.c_void_p]
_LIBCRYPTO.EVP_aes_256_xts.restype = ctypes.c_void_p
_LIBCRYPTO.EVP_CipherInit_ex.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
    ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int,
]
_LIBCRYPTO.EVP_CIPHER_CTX_set_padding.argtypes = [ctypes.c_void_p, ctypes.c_int]
_LIBCRYPTO.EVP_CipherUpdate.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int),
    ctypes.c_char_p, ctypes.c_int,
]


def xts_crypt(key: bytes, data: bytes, encrypt: bool, sector_size: int,
              iv_step: int, iv_base: int = 0) -> bytes:
    """Encrypt or decrypt data with AES-256-XTS matching either SW plain64 or ANS DUN."""
    assert len(key) == 64
    assert len(data) % sector_size == 0
    ctx = _LIBCRYPTO.EVP_CIPHER_CTX_new()
    assert ctx
    cipher = _LIBCRYPTO.EVP_aes_256_xts()
    out = bytearray(len(data))
    out_buf = ctypes.create_string_buffer(sector_size)
    outl = ctypes.c_int(0)
    try:
        for i in range(0, len(data), sector_size):
            iv = struct.pack("<QQ", iv_base + (i // sector_size) * iv_step, 0)
            rc = _LIBCRYPTO.EVP_CipherInit_ex(ctx, cipher, None, key, iv, 1 if encrypt else 0)
            assert rc == 1
            assert _LIBCRYPTO.EVP_CIPHER_CTX_set_padding(ctx, 0) == 1
            rc = _LIBCRYPTO.EVP_CipherUpdate(ctx, out_buf, ctypes.byref(outl),
                                             data[i:i + sector_size], sector_size)
            assert rc == 1 and outl.value == sector_size
            out[i:i + sector_size] = out_buf.raw
    finally:
        _LIBCRYPTO.EVP_CIPHER_CTX_free(ctx)
    return bytes(out)


def deterministic_pattern(size: int, seed: bytes = b"aurora-fv-test") -> bytes:
    """Fast reproducible high-entropy payload."""
    out = bytearray()
    counter = 0
    while len(out) < size:
        block = hashlib.sha512(seed + struct.pack("<Q", counter)).digest()
        # Expand 64 bytes -> 4096 bytes deterministically with counter mix.
        out.extend(block * 64)
        counter += 1
    return bytes(out[:size])


class MigrateRootBase(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="aurora-fv-mig-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.mock = os.path.join(self.dir, "mock")
        os.mkdir(self.mock)
        self.root_dir = os.path.join(self.dir, "rootfs")
        self.boot_dir = os.path.join(self.dir, "boot")
        os.makedirs(os.path.join(self.root_dir, "etc", "default", "grub.d"))
        os.makedirs(os.path.join(self.root_dir, "etc", "kernel"))
        os.makedirs(self.boot_dir)
        self.pass_file = self.write("pass", b"correct-horse-battery-staple")
        self.wrong_pass_file = self.write("wrong-pass", b"wrong-passphrase")

    def path(self, name: str) -> str:
        return os.path.join(self.dir, name)

    def write(self, name: str, data: bytes) -> str:
        p = self.path(name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def new_disk(self, name: str = "disk", size: int = 64 * MIB) -> str:
        p = self.path(name)
        with open(p, "wb") as f:
            f.truncate(size)
        return p

    def run_tool(self, *args, want=0, fault=None, extra_env=None):
        env = {**os.environ, "MOCK_DIR": self.mock}
        if fault is not None:
            env["AURORA_TEST_FAULT"] = fault
        if extra_env:
            env.update(extra_env)
        run = subprocess.run([TOOL, *args], capture_output=True, stdin=subprocess.DEVNULL,
                             timeout=120, env=env)
        if want is not None:
            self.assertEqual(run.returncode, want, (args, run.stdout.decode(errors="replace"),
                                                    run.stderr.decode(errors="replace")))
        return run

    def run_cryptsetup(self, *args, want=0):
        run = subprocess.run(["cryptsetup", *args], capture_output=True,
                             stdin=subprocess.DEVNULL, timeout=120)
        self.assertEqual(run.returncode, want, (args, run.stdout.decode(errors="replace"),
                                                run.stderr.decode(errors="replace")))
        return run

    def luks_uuid(self, disk: str) -> str:
        return self.run_cryptsetup("luksUUID", disk).stdout.decode().strip()

    def luks_json(self, disk: str) -> dict:
        with open(disk, "rb") as f:
            binary = f.read(4096)
            hdr_size = struct.unpack(">Q", binary[8:16])[0]
            area = f.read(hdr_size - 4096)
        return json.loads(area.rstrip(b"\0"))

    def dump_sw_volume_key(self, disk: str, key_file: str) -> bytes:
        vk_path = self.path("sw-vk.bin")
        if os.path.exists(vk_path):
            os.unlink(vk_path)
        self.run_cryptsetup("luksDump", "--dump-volume-key",
                            "--key-file", key_file,
                            "--volume-key-file", vk_path, disk)
        with open(vk_path, "rb") as f:
            return f.read()

    def decrypt_ans_via_mock(self, disk: str, key_file: str, name: str = "verify-ans") -> bytes:
        """Open ANS volume in mock, extract mock wrapped key, and decrypt data region."""
        self.run_tool("open", "--key-file", key_file, disk, name)
        try:
            with open(os.path.join(self.mock, "map-" + name), "rb") as f:
                v = MAP.unpack(f.read())
            mock_key = v[8]
            start_bytes = v[6] * 512
            size_bytes = v[7] * 512
        finally:
            self.run_tool("close", name)
        k1 = hmac.new(mock_key, b"mock-ans-xts-k1", hashlib.sha256).digest()
        k2 = hmac.new(mock_key, b"mock-ans-xts-k2", hashlib.sha256).digest()
        with open(disk, "rb") as f:
            f.seek(start_bytes)
            ct = f.read(size_bytes)
        return xts_crypt(k1 + k2, ct, encrypt=False, sector_size=4096, iv_step=1)

    def make_sw_luks_disk(self, name: str = "sw.img", size: int = 24 * MIB,
                          sector_size: int = 4096):
        """Create a real SW LUKS2 volume with cryptsetup and write encrypted pattern data."""
        disk = self.new_disk(name, size)
        self.run_cryptsetup(
            "luksFormat", "--type", "luks2",
            "--cipher", "aes-xts-plain64", "--key-size", "512",
            "--sector-size", str(sector_size),
            "--offset", str(DATA_AT // 512),
            "--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000",
            "--batch-mode", "--key-file", self.pass_file, disk,
        )
        vk = self.dump_sw_volume_key(disk, self.pass_file)
        data_len = size - DATA_AT
        plaintext = deterministic_pattern(data_len, seed=f"sw-{sector_size}".encode())
        ct = xts_crypt(vk, plaintext, encrypt=True,
                       sector_size=sector_size, iv_step=sector_size // 512)
        with open(disk, "r+b") as f:
            f.seek(DATA_AT)
            f.write(ct)
        return disk, plaintext, self.luks_uuid(disk)

    def read_bytes(self, path: str) -> bytes:
        with open(path, "rb") as f:
            return f.read()

    def make_btrfs_disk(self, name: str = "btrfs.img", disk_size: int = 64 * MIB,
                        shrunk: bool = True, mixed: bool = True) -> tuple[str, bytes, str]:
        """Create a real Btrfs filesystem image (already shrunk by 32 MiB if requested)."""
        if not shutil.which("mkfs.btrfs") or not shutil.which("btrfs"):
            self.skipTest("btrfs-progs (mkfs.btrfs/btrfs) not installed")
        disk = self.new_disk(name, disk_size)
        fs_size = disk_size - REDUCE_BYTES if shrunk else disk_size
        cmd = ["mkfs.btrfs", "-f", "-q"]
        if mixed:
            cmd.append("-M")
        cmd.extend(["-b", str(fs_size), disk])
        run = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL, timeout=60)
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
        self.verify_btrfs_image(disk, fs_size)
        with open(disk, "rb") as f:
            sb = f.read(65536 + 4096)[65536:]
            self.assertEqual(sb[0x40:0x48], b"_BHRfS_M")
            raw_uuid = sb[0x20:0x30]
            btrfs_uuid = (
                f"{raw_uuid[0:4].hex()}-{raw_uuid[4:6].hex()}-{raw_uuid[6:8].hex()}-"
                f"{raw_uuid[8:10].hex()}-{raw_uuid[10:16].hex()}"
            )
            f.seek(0)
            plain_bytes = f.read(fs_size)
        return disk, plain_bytes, btrfs_uuid

    def verify_btrfs_image(self, image_path: str, expected_len: int | None = None):
        """Run `btrfs check --readonly` against a Btrfs image file."""
        target = image_path
        tmp_path = None
        if expected_len is not None:
            tmp_path = self.path("btrfs-check-slice.img")
            with open(image_path, "rb") as src, open(tmp_path, "wb") as dst:
                dst.write(src.read(expected_len))
            target = tmp_path
        try:
            run = subprocess.run(["btrfs", "check", "--readonly", target],
                                 capture_output=True, stdin=subprocess.DEVNULL, timeout=60)
            self.assertEqual(run.returncode, 0,
                             (run.stdout.decode(errors="replace"),
                              run.stderr.decode(errors="replace")))
        finally:
            if tmp_path and os.path.exists(tmp_path):
                os.unlink(tmp_path)

    def seed_fake_etc(self, btrfs_uuid: str):
        with open(os.path.join(self.root_dir, "etc", "fstab"), "w") as f:
            f.write(f"/dev/nvme0n1p7 / btrfs subvol=@,compress=zstd:1 0 0\n")
            f.write("UUID=1234-5678 /boot vfat defaults 0 2\n")
        with open(os.path.join(self.root_dir, "etc", "crypttab"), "w") as f:
            f.write("# existing crypttab\n")
        with open(os.path.join(self.root_dir, "etc", "kernel", "cmdline"), "w") as f:
            f.write("quiet splash root=/dev/nvme0n1p7\n")
        with open(os.path.join(self.root_dir, "etc", "default", "grub"), "w") as f:
            f.write('GRUB_CMDLINE_LINUX="quiet"\n')


class TestSwAnsMigration(MigrateRootBase):
    def test_roundtrip_sw_to_ans_to_sw_4k_sectors(self):
        disk, plaintext, orig_uuid = self.make_sw_luks_disk(size=24 * MIB, sector_size=4096)

        # Dry run touches nothing.
        before_sha = hashlib.sha256(self.read_bytes(disk)).hexdigest()
        dry = self.run_tool("migrate", "--to-ans", "--dry-run", disk)
        self.assertIn("SW LUKS2", dry.stdout.decode())
        self.assertEqual(hashlib.sha256(self.read_bytes(disk)).hexdigest(), before_sha)

        # SW -> ANS requires --experimental.
        self.run_tool("migrate", "--to-ans", "--yes", "--key-file", self.pass_file, disk, want=2)

        # Perform SW -> ANS migration.
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk)
        self.assertEqual(self.luks_uuid(disk), orig_uuid)
        meta = self.luks_json(disk)
        self.assertEqual(meta["segments"]["0"]["encryption"], "aurora_sep_ans-xts-plain64")
        self.assertNotIn("requirements", meta["config"])

        # Verify every single decrypted byte matches original plaintext via mock ANS!
        got_ans = self.decrypt_ans_via_mock(disk, self.pass_file)
        self.assertEqual(hashlib.sha256(got_ans).hexdigest(),
                         hashlib.sha256(plaintext).hexdigest())

        # Already ANS -> refuses --to-ans.
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--key-file", self.pass_file, disk, want=1)

        # Perform ANS -> SW migration.
        self.run_tool("migrate", "--to-sw", "--yes",
                      "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk)
        self.assertEqual(self.luks_uuid(disk), orig_uuid)
        meta = self.luks_json(disk)
        self.assertEqual(meta["segments"]["0"]["encryption"], "aes-xts-plain64")
        self.assertEqual(meta["segments"]["0"]["sector_size"], 4096)

        # Verify SW volume using stock cryptsetup luksDump + OpenSSL XTS!
        vk = self.dump_sw_volume_key(disk, self.pass_file)
        with open(disk, "rb") as f:
            f.seek(DATA_AT)
            ct = f.read(len(plaintext))
        got_sw = xts_crypt(vk, ct, encrypt=False, sector_size=4096, iv_step=8)
        self.assertEqual(hashlib.sha256(got_sw).hexdigest(),
                         hashlib.sha256(plaintext).hexdigest())

    def test_sw_512b_sectors_to_ans_and_back(self):
        disk, plaintext, orig_uuid = self.make_sw_luks_disk(size=22 * MIB, sector_size=512)
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk)
        self.assertEqual(self.luks_uuid(disk), orig_uuid)
        got_ans = self.decrypt_ans_via_mock(disk, self.pass_file)
        self.assertEqual(got_ans, plaintext)

        self.run_tool("migrate", "--to-sw", "--yes",
                      "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk)
        vk = self.dump_sw_volume_key(disk, self.pass_file)
        with open(disk, "rb") as f:
            f.seek(DATA_AT)
            ct = f.read(len(plaintext))
        self.assertEqual(xts_crypt(vk, ct, encrypt=False, sector_size=4096, iv_step=8),
                         plaintext)

    def test_wrong_passphrase_leaves_disk_untouched(self):
        disk, _, _ = self.make_sw_luks_disk(size=20 * MIB)
        before = self.read_bytes(disk)
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--pbkdf2-iterations", "1000",
                      "--key-file", self.wrong_pass_file, disk, want=3)
        self.assertEqual(self.read_bytes(disk), before)

    def test_refuses_non_ans_disk_and_apple_partition(self):
        disk, _, _ = self.make_sw_luks_disk(size=20 * MIB)
        with open(os.path.join(self.mock, "plain-disk"), "w"):
            pass
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--key-file", self.pass_file, disk, want=1)
        os.unlink(os.path.join(self.mock, "plain-disk"))
        with open(os.path.join(self.mock, "part-type"), "w") as f:
            f.write("7c3457ef-0000-11aa-aa11-00306543ecac")
        self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                      "--key-file", self.pass_file, disk, want=1)


class TestPowerCutCrashRecovery(MigrateRootBase):
    def test_sw_to_ans_power_cut_points(self):
        faults = [
            "before_first_chunk",
            "mid_chunk_corrupt:0",
            "mid_chunk_corrupt:2",
            "after_chunk_write:1",
            "after_chunk_commit:1",
            "mid_header_commit",
        ]
        for fault in faults:
            with self.subTest(fault=fault):
                disk, plaintext, orig_uuid = self.make_sw_luks_disk(
                    name=f"sw-cut-{fault.replace(':', '_')}.img", size=22 * MIB)
                # Inject simulated power cut (exit 99 via _exit).
                self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                              "--pbkdf2-iterations", "1000",
                              "--key-file", self.pass_file, disk,
                              want=99, fault=fault)

                # Neither aurora-sep-luks open nor normal migrate --to-ans may touch it.
                if fault != "mid_header_commit":
                    res = self.run_tool("open", "--test", "--key-file", self.pass_file,
                                        disk, want=1)
                    self.assertIn("migration in progress", res.stderr.decode())

                # Resume cleanly!
                self.run_tool("migrate", "--resume", "--key-file", self.pass_file, disk)
                self.assertEqual(self.luks_uuid(disk), orig_uuid)
                got = self.decrypt_ans_via_mock(disk, self.pass_file)
                self.assertEqual(hashlib.sha256(got).hexdigest(),
                                 hashlib.sha256(plaintext).hexdigest())

    def test_ans_to_sw_power_cut_points(self):
        faults = [
            "before_first_chunk",
            "mid_chunk_corrupt:0",
            "mid_chunk_corrupt:2",
            "after_chunk_write:1",
            "mid_header_commit",
        ]
        for fault in faults:
            with self.subTest(fault=fault):
                disk, plaintext, orig_uuid = self.make_sw_luks_disk(
                    name=f"ans-cut-{fault.replace(':', '_')}.img", size=22 * MIB)
                self.run_tool("migrate", "--to-ans", "--experimental", "--yes",
                              "--pbkdf2-iterations", "1000",
                              "--key-file", self.pass_file, disk)

                self.run_tool("migrate", "--to-sw", "--yes",
                              "--pbkdf2-iterations", "1000",
                              "--key-file", self.pass_file, disk,
                              want=99, fault=fault)

                self.run_tool("migrate", "--resume", "--key-file", self.pass_file, disk)
                self.assertEqual(self.luks_uuid(disk), orig_uuid)
                vk = self.dump_sw_volume_key(disk, self.pass_file)
                with open(disk, "rb") as f:
                    f.seek(DATA_AT)
                    ct = f.read(len(plaintext))
                got = xts_crypt(vk, ct, encrypt=False, sector_size=4096, iv_step=8)
                self.assertEqual(hashlib.sha256(got).hexdigest(),
                                 hashlib.sha256(plaintext).hexdigest())

    def test_plain_to_ans_power_cut_points_with_btrfs(self):
        faults = [
            "after_moved_16m",
            "before_first_chunk",
            "after_chunk_write:2",
            "after_chunk_commit:2",
            "before_wipe_tail",
            "mid_header_commit",
        ]
        for fault in faults:
            with self.subTest(fault=fault):
                disk, plain_btrfs, _ = self.make_btrfs_disk(
                    name=f"btrfs-enc-{fault.replace(':', '_')}.img", disk_size=64 * MIB)
                self.run_tool("enable-root", "--mode", "ans", "--offline", "--no-initramfs",
                              "--experimental", "--yes", "--pbkdf2-iterations", "1000",
                              "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                              "--key-file", self.pass_file, disk,
                              want=99, fault=fault)

                self.run_tool("migrate", "--resume", "--key-file", self.pass_file, disk)
                got = self.decrypt_ans_via_mock(disk, self.pass_file)
                self.assertEqual(hashlib.sha256(got[:len(plain_btrfs)]).hexdigest(),
                                 hashlib.sha256(plain_btrfs).hexdigest())
                # Verify real Btrfs filesystem integrity on decrypted ANS payload!
                dec_path = self.write("dec-btrfs.img", got[:len(plain_btrfs)])
                self.verify_btrfs_image(dec_path)

    def test_ans_to_plain_power_cut_points_with_btrfs(self):
        faults = [
            "before_first_chunk",
            "after_chunk_write:2",
            "after_chunk_commit:2",
        ]
        for fault in faults:
            with self.subTest(fault=fault):
                disk, plain_btrfs, _ = self.make_btrfs_disk(
                    name=f"btrfs-dec-{fault.replace(':', '_')}.img", disk_size=64 * MIB)
                self.run_tool("enable-root", "--mode", "ans", "--offline", "--no-initramfs",
                              "--experimental", "--yes", "--pbkdf2-iterations", "1000",
                              "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                              "--key-file", self.pass_file, disk)
                hdr_file = os.path.join(self.boot_dir, f"dec-{fault.replace(':', '_')}.hdr")
                self.run_tool("disable-root", "--offline", "--no-initramfs", "--yes",
                              "--header-file", hdr_file,
                              "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                              "--key-file", self.pass_file, disk,
                              want=99, fault=fault)
                self.assertTrue(os.path.exists(hdr_file))

                self.run_tool("migrate", "--resume", "--header-file", hdr_file,
                              "--key-file", self.pass_file, disk)
                self.assertFalse(os.path.exists(hdr_file))
                with open(disk, "rb") as f:
                    restored = f.read(len(plain_btrfs))
                self.assertEqual(hashlib.sha256(restored).hexdigest(),
                                 hashlib.sha256(plain_btrfs).hexdigest())
                self.verify_btrfs_image(disk, len(plain_btrfs))

    def test_sw_to_plain_power_cut_points_with_btrfs(self):
        for fault in ("before_first_chunk", "after_chunk_write:2", "after_chunk_commit:2"):
            with self.subTest(fault=fault):
                disk, plain_btrfs, _ = self.make_btrfs_disk(
                    name=f"btrfs-swdec-{fault.replace(':', '_')}.img", disk_size=64 * MIB)
                self.run_tool("enable-root", "--mode", "sw", "--offline", "--no-initramfs",
                              "--yes", "--pbkdf2-iterations", "1000",
                              "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                              "--key-file", self.pass_file, disk)
                hdr_file = os.path.join(self.boot_dir, f"swdec-{fault.replace(':', '_')}.hdr")
                self.run_tool("disable-root", "--offline", "--no-initramfs", "--yes",
                              "--header-file", hdr_file,
                              "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                              "--key-file", self.pass_file, disk,
                              want=99, fault=fault)
                self.assertTrue(os.path.exists(hdr_file))

                self.run_tool("migrate", "--resume", "--header-file", hdr_file,
                              "--key-file", self.pass_file, disk)
                self.assertFalse(os.path.exists(hdr_file))
                with open(disk, "rb") as f:
                    restored = f.read(len(plain_btrfs))
                self.assertEqual(hashlib.sha256(restored).hexdigest(),
                                 hashlib.sha256(plain_btrfs).hexdigest())
                self.verify_btrfs_image(disk, len(plain_btrfs))


class TestRootEnableDisableAndStaging(MigrateRootBase):
    def test_enable_disable_root_btrfs_ans_offline_and_configs(self):
        # Standard non-mixed Btrfs root (>= 112 MiB fs + 32 MiB LUKS2 headroom = 144 MiB).
        disk, plain_btrfs, btrfs_uuid = self.make_btrfs_disk(name="root-ans.img",
                                                             disk_size=144 * MIB,
                                                             mixed=False)
        self.seed_fake_etc(btrfs_uuid)

        # Dry run leaves disk and configs untouched.
        dry = self.run_tool("enable-root", "--mode", "ans", "--offline", "--dry-run",
                            "--root-dir", self.root_dir, "--boot-dir", self.boot_dir, disk)
        self.assertIn("FileVault SEP ANS", dry.stdout.decode())
        self.assertIn(btrfs_uuid, dry.stdout.decode())

        # Enable ANS root offline.
        self.run_tool("enable-root", "--mode", "ans", "--offline", "--no-initramfs",
                      "--experimental", "--yes", "--pbkdf2-iterations", "1000",
                      "--name", "cryptroot",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                      "--key-file", self.pass_file, disk)
        luks_uuid = self.luks_uuid(disk)

        # Verify /etc/crypttab, /etc/fstab, GRUB drop-in, and /etc/kernel/cmdline.
        crypttab = self.read_bytes(os.path.join(self.root_dir, "etc", "crypttab")).decode()
        self.assertIn(f"cryptroot UUID={luks_uuid} none luks,noauto,x-aurora-sep-ans", crypttab)
        fstab = self.read_bytes(os.path.join(self.root_dir, "etc", "fstab")).decode()
        self.assertIn(f"UUID={btrfs_uuid} / btrfs", fstab)
        cmdline = self.read_bytes(os.path.join(self.root_dir, "etc", "kernel", "cmdline")).decode()
        self.assertIn(f"aurora.sep.ans.uuid={luks_uuid}", cmdline)
        self.assertIn("aurora.sep.ans.name=cryptroot", cmdline)
        self.assertIn(f"root=UUID={btrfs_uuid}", cmdline)
        grub_dropin = os.path.join(self.root_dir, "etc", "default", "grub.d",
                                   "50-aurora-sep-luks.cfg")
        self.assertTrue(os.path.exists(grub_dropin))
        self.assertIn(f"aurora.sep.ans.uuid={luks_uuid}", self.read_bytes(grub_dropin).decode())

        # Verify decrypted ANS payload holds the intact Btrfs filesystem!
        got = self.decrypt_ans_via_mock(disk, self.pass_file)
        self.assertEqual(hashlib.sha256(got[:len(plain_btrfs)]).hexdigest(),
                         hashlib.sha256(plain_btrfs).hexdigest())
        dec_img = self.write("ans-root-dec.img", got[:len(plain_btrfs)])
        self.verify_btrfs_image(dec_img)

        # Disable root back to plaintext Btrfs!
        self.run_tool("disable-root", "--offline", "--no-initramfs", "--yes",
                      "--name", "cryptroot",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                      "--key-file", self.pass_file, disk)
        with open(disk, "rb") as f:
            restored = f.read(len(plain_btrfs))
        self.assertEqual(hashlib.sha256(restored).hexdigest(),
                         hashlib.sha256(plain_btrfs).hexdigest())
        self.verify_btrfs_image(disk, len(plain_btrfs))

        # Configs cleanly reverted.
        self.assertNotIn(luks_uuid,
                         self.read_bytes(os.path.join(self.root_dir, "etc", "crypttab")).decode())
        self.assertFalse(os.path.exists(grub_dropin))
        cmdline_after = self.read_bytes(
            os.path.join(self.root_dir, "etc", "kernel", "cmdline")).decode()
        self.assertNotIn("aurora.sep.ans.uuid=", cmdline_after)
        self.assertIn(f"root=UUID={btrfs_uuid}", cmdline_after)

    def test_enable_disable_root_btrfs_sw_offline_and_configs(self):
        disk, plain_btrfs, btrfs_uuid = self.make_btrfs_disk(name="root-sw.img",
                                                             disk_size=144 * MIB,
                                                             mixed=False)
        self.seed_fake_etc(btrfs_uuid)

        self.run_tool("enable-root", "--mode", "sw", "--offline", "--no-initramfs",
                      "--yes", "--pbkdf2-iterations", "1000",
                      "--name", "root",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                      "--key-file", self.pass_file, disk)
        luks_uuid = self.luks_uuid(disk)
        meta = self.luks_json(disk)
        self.assertEqual(meta["segments"]["0"]["encryption"], "aes-xts-plain64")

        crypttab = self.read_bytes(os.path.join(self.root_dir, "etc", "crypttab")).decode()
        self.assertIn(f"root UUID={luks_uuid} none luks,discard", crypttab)
        cmdline = self.read_bytes(os.path.join(self.root_dir, "etc", "kernel", "cmdline")).decode()
        self.assertIn(f"rd.luks.name={luks_uuid}=root", cmdline)
        self.assertIn(f"root=UUID={btrfs_uuid}", cmdline)

        # Verify SW decrypt restores byte-exact Btrfs + cleans configs.
        self.run_tool("disable-root", "--offline", "--no-initramfs", "--yes",
                      "--name", "root",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                      "--key-file", self.pass_file, disk)
        with open(disk, "rb") as f:
            restored = f.read(len(plain_btrfs))
        self.assertEqual(hashlib.sha256(restored).hexdigest(),
                         hashlib.sha256(plain_btrfs).hexdigest())
        self.verify_btrfs_image(disk, len(plain_btrfs))
        self.assertNotIn(luks_uuid,
                         self.read_bytes(os.path.join(self.root_dir, "etc", "crypttab")).decode())

    def test_live_stage_and_initramfs_stage_exec_ans_roundtrip(self):
        """Simulate full live-OS staging (pre-minted ANS header while xART is writable)
        followed by initramfs stage-exec (where APPLE_SEP_ANS_CREATE is refused with -EROFS!)."""
        disk, plain_btrfs, btrfs_uuid = self.make_btrfs_disk(name="root-staged.img",
                                                             disk_size=64 * MIB)
        self.seed_fake_etc(btrfs_uuid)

        # Phase 1: Running OS stages enable-root --mode ans (pre-mints SEP ANS header).
        self.run_tool("enable-root", "--mode", "ans", "--stage", "--no-initramfs",
                      "--experimental", "--yes", "--pbkdf2-iterations", "1000",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir,
                      "--key-file", self.pass_file, disk)
        stage_conf = os.path.join(self.boot_dir, "aurora-sep-luks", "stage.conf")
        prep_hdr = os.path.join(self.boot_dir, "aurora-sep-luks", "stage-target.hdr")
        self.assertTrue(os.path.exists(stage_conf))
        self.assertTrue(os.path.exists(prep_hdr))

        # Phase 2: Simulate initramfs where APPLE_SEP_ANS_CREATE always fails with -EROFS!
        with open(os.path.join(self.mock, "fail-create"), "w") as f:
            f.write("30 99 0\n")  # EROFS = 30
        self.run_tool("stage-exec", "--boot-dir", self.boot_dir, "--no-initramfs",
                      "--key-file", self.pass_file)
        self.assertFalse(os.path.exists(stage_conf))
        self.assertFalse(os.path.exists(prep_hdr))

        # Verify encrypted ANS root matches exact Btrfs!
        got = self.decrypt_ans_via_mock(disk, self.pass_file)
        self.assertEqual(hashlib.sha256(got[:len(plain_btrfs)]).hexdigest(),
                         hashlib.sha256(plain_btrfs).hexdigest())

        # Phase 3: Stage disable-root, inject crash during stage-exec, then re-run stage-exec!
        self.run_tool("disable-root", "--stage", "--no-initramfs", "--yes",
                      "--root-dir", self.root_dir, "--boot-dir", self.boot_dir, disk)
        self.assertTrue(os.path.exists(stage_conf))
        self.run_tool("stage-exec", "--boot-dir", self.boot_dir, "--root-dir", self.root_dir,
                      "--no-initramfs", "--key-file", self.pass_file,
                      want=99, fault="after_chunk_write:1")
        # stage.conf still exists so next boot auto-resumes!
        self.assertTrue(os.path.exists(stage_conf))
        self.run_tool("stage-exec", "--boot-dir", self.boot_dir, "--root-dir", self.root_dir,
                      "--no-initramfs", "--key-file", self.pass_file)
        self.assertFalse(os.path.exists(stage_conf))
        with open(disk, "rb") as f:
            restored = f.read(len(plain_btrfs))
        self.assertEqual(hashlib.sha256(restored).hexdigest(),
                         hashlib.sha256(plain_btrfs).hexdigest())
        self.verify_btrfs_image(disk, len(plain_btrfs))

    def test_unshrunk_btrfs_refused_cleanly_without_root(self):
        if os.geteuid() == 0:
            self.skipTest("only tests non-root refusal")
        disk, _, _ = self.make_btrfs_disk(name="unshrunk.img", disk_size=64 * MIB, shrunk=False)
        before = self.read_bytes(disk)
        res = self.run_tool("enable-root", "--mode", "sw", "--offline", "--no-initramfs",
                            "--yes", "--key-file", self.pass_file, disk, want=1)
        self.assertIn("resize -32M", res.stderr.decode())
        self.assertEqual(self.read_bytes(disk), before)


if __name__ == "__main__":
    unittest.main()
