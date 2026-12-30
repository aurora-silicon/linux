# SPDX-License-Identifier: GPL-2.0-only
"""Comprehensive host tests for aurora-sep-luks migrate, enable-root, disable-root,
stage-exec, Btrfs integrity, and power-cut crash recovery."""

import ctypes
import errno
import hashlib
import hmac
import json
import os
import pty
import resource
import select
import shutil
import signal
import struct
import subprocess
import tempfile
import termios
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


def fs_type(path):
    return subprocess.check_output(["stat", "-f", "-c", "%T", path], text=True).strip()


class MigrateRootBase(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="aurora-fv-mig-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.mock = os.path.join(self.dir, "mock")
        os.mkdir(self.mock)
        self.root_dir = os.path.join(self.dir, "rootfs")
        # /tmp can be tmpfs. Exercise the production storage checks even then.
        self.boot_dir = os.path.join(self.dir, "boot")
        if fs_type(self.dir) in ("tmpfs", "ramfs"):
            self.boot_dir = tempfile.mkdtemp(prefix="boot-", dir=HERE)
            self.addCleanup(shutil.rmtree, self.boot_dir, True)
        os.makedirs(os.path.join(self.root_dir, "etc", "default", "grub.d"))
        os.makedirs(os.path.join(self.root_dir, "etc", "kernel"))
        os.makedirs(self.boot_dir, exist_ok=True)
        self.overlay = fs_type(self.boot_dir) == "overlayfs"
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

    def tool_env(self, fault=None, extra_env=None):
        env = {**os.environ, "MOCK_DIR": self.mock}
        env.pop("AURORA_TEST_OVERLAY_BOOT", None)
        if self.overlay:
            env["AURORA_TEST_OVERLAY_BOOT"] = self.boot_dir
        if fault is not None:
            env["AURORA_TEST_FAULT"] = fault
        if extra_env:
            env.update(extra_env)
        return env

    def run_tool(self, *args, want=0, fault=None, extra_env=None):
        run = subprocess.run([TOOL, *args], capture_output=True, stdin=subprocess.DEVNULL,
                             start_new_session=True, timeout=120,
                             env=self.tool_env(fault=fault, extra_env=extra_env))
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


class TestRootStageRecovery(MigrateRootBase):
    @property
    def conf(self):
        return os.path.join(self.boot_dir, "aurora-sep-luks", "stage.conf")

    def stage(self, action, disk, *opts, boot=None, want=0, rebuild=False):
        flags = [] if rebuild else ["--no-initramfs"]
        return self.run_tool(action, "--stage", "--yes", *flags, *opts,
                             "--root-dir", self.root_dir, "--boot-dir", boot or self.boot_dir,
                             "--key-file", self.pass_file, disk, want=want)

    def enable(self, disk, mode, **kwargs):
        return self.stage("enable-root", disk, "--mode", mode, "--experimental",
                          "--pbkdf2-iterations", "1000", **kwargs)

    def execute(self, fault=None, want=0, wrong=False):
        return self.run_tool("stage-exec", "--boot-dir", self.boot_dir,
                             "--root-dir", self.root_dir, "--no-initramfs",
                             "--key-file", self.wrong_pass_file if wrong else self.pass_file,
                             fault=fault, want=want)

    def moved_boot(self):
        old = self.boot_dir
        self.boot_dir = old + "-remounted"
        self.addCleanup(shutil.rmtree, self.boot_dir, True)
        os.rename(old, self.boot_dir)
        return old

    def fields(self):
        return dict(line.split("=", 1) for line in self.read_bytes(self.conf).decode().splitlines())

    def test_moved_boot_prepared_ans(self):
        disk, plain, _ = self.make_btrfs_disk()
        if self.overlay:
            # Even the mock must refuse a different path on the same overlay.
            result = self.enable(disk, "ans", boot=self.path("other-boot"), want=1)
            self.assertIn(b"volatile storage", result.stderr)
        self.enable(disk, "ans")
        rel = self.fields()["prepared_header"]
        self.assertEqual(rel, "aurora-sep-luks/stage-target.hdr")
        old = self.moved_boot()
        self.write("mock/fail-create", b"30 99 0\n")
        self.execute(fault="after_chunk_commit:2", want=99)
        self.assertTrue(os.path.isfile(os.path.join(self.boot_dir, rel)))
        self.assertFalse(os.path.exists(old))
        self.execute()
        self.assertFalse(os.path.exists(self.conf))
        self.assertFalse(os.path.exists(os.path.join(self.boot_dir, rel)))
        self.assertEqual(self.decrypt_ans_via_mock(disk, self.pass_file)[:len(plain)], plain)

    def test_moved_boot_recovery_header(self):
        disk, plain, _ = self.make_btrfs_disk()
        self.enable(disk, "ans")
        self.execute()
        self.stage("disable-root", disk)
        rel = self.fields()["header_file"]
        self.assertEqual(rel, f"aurora-sep-luks/decrypt-{self.luks_uuid(disk)}.hdr")
        old = self.moved_boot()
        self.execute(fault="after_chunk_commit:2", want=99)
        self.assertFalse(os.path.exists(old))
        self.assertTrue(os.path.isfile(os.path.join(self.boot_dir, rel)))
        self.execute()
        self.assertFalse(os.path.exists(self.conf))
        self.assertFalse(os.path.exists(os.path.join(self.boot_dir, rel)))
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
        self.verify_btrfs_image(disk, len(plain))

    def test_stage_paths_cannot_escape_boot(self):
        disk, _, _ = self.make_btrfs_disk()
        self.enable(disk, "ans")
        os.symlink(self.dir, os.path.join(self.boot_dir, "outside"))
        conf = self.read_bytes(self.conf)
        before = self.read_bytes(disk)
        for rel in ("/tmp/target", "a/../../target", "../target", "outside/target"):
            for key in ("prepared_header", "header_file"):
                with self.subTest(key=key, rel=rel):
                    self.write(self.conf, f"{key}={rel}\n".encode() + conf)
                    result = self.execute(want=1)
                    self.assertIn(b"malformed stage.conf", result.stderr)
                    self.assertEqual(self.read_bytes(disk), before)

    def test_tmpfs_refused(self):
        if not os.path.isdir("/dev/shm") or fs_type("/dev/shm") != "tmpfs":
            self.skipTest("no tmpfs at /dev/shm")
        with tempfile.TemporaryDirectory(dir="/dev/shm") as volatile:
            disk, _, _ = self.make_btrfs_disk()
            result = self.enable(disk, "ans", boot=volatile, want=1)
            self.assertIn(b"volatile storage", result.stderr)
            self.enable(disk, "sw")
            self.execute()
            before = self.read_bytes(disk)
            for execution in ("--stage", "--offline"):
                result = self.run_tool("disable-root", execution, "--yes", "--no-initramfs",
                                       "--root-dir", self.root_dir, "--boot-dir", volatile,
                                       "--key-file", self.pass_file, disk, want=1)
                self.assertIn(b"volatile storage", result.stderr)
                self.assertEqual(self.read_bytes(disk), before)
            self.assertEqual(os.listdir(os.path.join(volatile, "aurora-sep-luks")), [])

    def test_no_btrfs_until_decrypt_committed(self):
        for mode in ("ans", "sw"):
            with self.subTest(mode=mode):
                disk, plain, fsid = self.make_btrfs_disk(disk_size=144 * MIB, mixed=False)
                self.enable(disk, mode)
                self.execute()
                self.stage("disable-root", disk)
                self.execute(fault="after_chunk_commit:60", want=99)
                self.execute(want=3, wrong=True)
                self.assertTrue(os.path.isfile(self.conf))
                for fault in (None, "after_chunk_commit:64", "before_restore_supers",
                              "mid_super_restore:1", "mid_super_restore:0"):
                    if fault:
                        self.execute(fault=fault, want=99)
                    probe = subprocess.run(["blkid", "-p", "-o", "export", disk],
                                           capture_output=True)
                    self.assertNotIn(b"TYPE=btrfs", probe.stdout)
                    self.assertNotIn(fsid.encode(), probe.stdout)
                    with open(disk, "rb") as image:
                        for offset in (65536, 64 * MIB):
                            image.seek(offset + 0x40)
                            if offset == 64 * MIB and fault == "mid_super_restore:0":
                                # Backup was published after all ciphertext was consumed.
                                self.assertEqual(image.read(8), b"_BHRfS_M")
                            else:
                                self.assertNotEqual(image.read(8), b"_BHRfS_M")
                self.execute(fault="after_restore_supers", want=99)
                self.execute(fault="after_decrypt_done", want=99)
                self.assertTrue(os.path.isfile(self.conf))
                self.execute()
                self.assertEqual(subprocess.check_output(
                    ["blkid", "-p", "-s", "UUID", "-o", "value", disk]).decode().strip(), fsid)
                restored = self.read_bytes(disk)
                self.assertEqual(hashlib.sha256(restored[:len(plain)]).digest(),
                                 hashlib.sha256(plain).digest())
                # The datashift is 16 MiB, independent of the 32 MiB Btrfs shrink.
                self.assertFalse(any(restored[-DATA_AT:]))
                self.verify_btrfs_image(disk)

    def init_sw_journal(self, disk, uuid):
        # A real cryptsetup datashift journal before the first data chunk.
        self.run_cryptsetup("reencrypt", "--encrypt", "--init-only", "--type", "luks2",
                            "--cipher", "aes-xts-plain64", "--key-size", "512",
                            "--sector-size", "4096", "--reduce-device-size", "32M",
                            "--uuid", uuid, "--pbkdf", "pbkdf2", "--pbkdf-force-iterations",
                            "1000", "--batch-mode", "--disable-locks",
                            "--key-file", self.pass_file, disk)

    def test_sw_crash_recovery(self):
        disk, plain, _ = self.make_btrfs_disk(disk_size=96 * MIB)
        self.enable(disk, "sw")
        uuid = self.fields()["luks_uuid"]
        self.init_sw_journal(disk, uuid)

        def interrupt_copy():
            # The first backward data write covers 64..80 MiB. Stop halfway
            # through it, after the journal commit, without a timing race.
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            resource.setrlimit(resource.RLIMIT_FSIZE, (72 * MIB, 72 * MIB))

        cut = subprocess.run(["cryptsetup", "reencrypt", "--resume-only", "--batch-mode",
                              "--disable-locks", "--force-offline-reencrypt",
                              "--key-file", self.pass_file, disk],
                             stdin=subprocess.DEVNULL, capture_output=True,
                             preexec_fn=interrupt_copy, timeout=120)
        self.assertEqual(cut.returncode, -signal.SIGXFSZ, cut.stderr)
        segments = self.luks_json(disk)["segments"].values()
        self.assertTrue(any("in-reencryption" in seg.get("flags", []) for seg in segments))
        before = self.read_bytes(disk)
        refusal = self.execute(want=1, wrong=True)
        self.assertIn(b"software encryption recovery failed", refusal.stderr)
        self.assertTrue(os.path.exists(self.conf))
        self.assertEqual(self.read_bytes(disk), before)
        self.execute()
        self.assertFalse(os.path.exists(self.conf))
        self.assertEqual(self.luks_uuid(disk), uuid)
        self.stage("disable-root", disk)
        self.execute()
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
        self.verify_btrfs_image(disk, len(plain))

    def test_sw_resume_only_and_completed_stage(self):
        disk, plain, _ = self.make_btrfs_disk()
        self.enable(disk, "sw")
        conf = self.read_bytes(self.conf)
        uuid = self.fields()["luks_uuid"]
        self.init_sw_journal(disk, uuid)
        before = self.read_bytes(disk)
        self.write(self.conf, conf.replace(uuid.encode(), b"unrelated-volume"))
        self.assertIn(b"does not match staged", self.execute(want=1).stderr)
        self.assertEqual(self.read_bytes(disk), before)
        self.write(self.conf, conf)
        self.execute()
        self.assertEqual(self.luks_uuid(disk), uuid)
        after = self.read_bytes(disk)
        self.write(self.conf, conf)
        self.execute()
        self.assertEqual(self.read_bytes(disk), after)
        self.stage("disable-root", disk)
        self.execute()
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)

    def test_ans_completed_stage_is_not_reencrypted(self):
        disk, plain, fsid = self.make_btrfs_disk(disk_size=96 * MIB)
        self.enable(disk, "ans")
        conf = self.read_bytes(self.conf)
        prep_path = os.path.join(self.boot_dir, self.fields()["prepared_header"])
        prep = self.read_bytes(prep_path)
        uuid = self.fields()["luks_uuid"]
        # Wrong Btrfs UUID must be refused before starting encryption.
        before = self.read_bytes(disk)
        self.write(self.conf, conf.replace(fsid.encode(), b"00000000-0000-4000-8000-000000000000"))
        self.assertIn(b"does not match staged ANS", self.execute(want=1).stderr)
        self.assertEqual(self.read_bytes(disk), before)
        # Complete staged ANS encryption normally.
        self.write(self.conf, conf)
        self.execute()
        self.assertFalse(os.path.exists(self.conf))
        self.assertEqual(self.luks_uuid(disk), uuid)
        after = self.read_bytes(disk)
        # Simulate power cut between journal wipe and stage.conf/target header removal.
        self.write(self.conf, conf)
        self.write(prep_path, prep)
        # Wrong LUKS UUID on already-encrypted disk must refuse without double-encrypting.
        self.write(self.conf, conf.replace(uuid.encode(), b"unrelated-volume"))
        self.assertIn(b"does not match staged ANS", self.execute(want=1).stderr)
        self.assertEqual(self.read_bytes(disk), after)
        # Matching LUKS UUID recognizes completed ANS conversion and cleans up safely.
        self.write(self.conf, conf)
        self.execute()
        self.assertFalse(os.path.exists(self.conf))
        self.assertFalse(os.path.exists(prep_path))
        self.assertEqual(self.read_bytes(disk), after)
        self.assertEqual(self.decrypt_ans_via_mock(disk, self.pass_file)[:len(plain)], plain)
        self.stage("disable-root", disk)
        self.execute()
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
        self.verify_btrfs_image(disk, len(plain))

    def test_grubby_live_entries_and_grub_defaults(self):
        stub = self.path("rootfs/usr/sbin/grubby")
        defaults = self.path("rootfs/etc/default/grub")
        os.makedirs(os.path.dirname(stub))
        os.rmdir(self.path("rootfs/etc/default/grub.d"))
        self.write(stub, b'#!/bin/sh\nprintf "%s\\n" "$@" >> "$MOCK_DIR/args"\n')
        os.chmod(stub, 0o755)
        for mode in ("ans", "sw"):
            with self.subTest(mode=mode):
                disk, _, fsid = self.make_btrfs_disk()
                self.seed_fake_etc(fsid)
                orig = self.read_bytes(defaults)
                self.write("mock/args", b"")
                self.enable(disk, mode, rebuild=True)
                uuid = self.fields()["luks_uuid"]
                args = (f"aurora.sep.ans.uuid={uuid} aurora.sep.ans.name=root" if mode == "ans"
                        else f"rd.luks.name={uuid}=root rd.luks.uuid={uuid}")
                self.assertIn(args, self.read_bytes(defaults).decode())
                self.execute()
                self.assertEqual(self.read_bytes(defaults).decode().count(args), 1)
                self.stage("disable-root", disk, rebuild=True)
                remove_args = (args if mode == "ans"
                               else f"{args} aurora.sep.luks.uuid={uuid} aurora.sep.luks.name=root")
                self.assertEqual(self.read_bytes(self.path("mock/args")).decode().splitlines(), [
                    "--update-kernel=ALL", f"--args={args} root=UUID={fsid}",
                    "--update-kernel=ALL", f"--remove-args={remove_args}"])
                self.execute()
                self.assertEqual(self.read_bytes(defaults), orig)

    def test_grubby_failure_is_reported(self):
        stub = self.path("rootfs/usr/sbin/grubby")
        os.makedirs(os.path.dirname(stub))
        self.write(stub, b"#!/bin/sh\nexit 1\n")
        os.chmod(stub, 0o755)
        disk, _, _ = self.make_btrfs_disk()
        result = self.enable(disk, "ans", rebuild=True, want=1)
        self.assertIn(b"grubby failed", result.stderr)

    def test_initramfs_hooks_stop_boot_on_stage_error(self):
        initrd = os.path.join(HERE, "..", "initrd")
        dracut = os.path.join(initrd, "dracut", "90aurora-sep-luks")
        service = self.read_bytes(os.path.join(dracut, "aurora-sep-luks.service"))
        self.assertIn(b"RequiredBy=sysroot.mount", service)
        self.assertIn(b"OnFailure=emergency.target", service)
        self.assertIn(b"sysroot.mount.requires/aurora-sep-luks.service",
                      self.read_bytes(os.path.join(dracut, "module-setup.sh")))
        os.makedirs(os.path.dirname(self.conf))
        self.write(self.conf, b"action=disable-root\n")
        for path, mkinit in ((os.path.join(dracut, "aurora-sep-luks-open.sh"), False),
                             (os.path.join(initrd, "mkinitcpio/hooks/aurora-sep-luks"), True)):
            script = self.read_bytes(path).decode()
            script = script.replace("/proc/cmdline", "/dev/null").replace(
                "/run/aurora-sep-boot", self.path("mount")).replace("/boot", self.boot_dir)
            prelude = """
modprobe() { :; }
udevadm() { :; }
aurora-sep-luks() { echo "$1"; return 3; }
launch_interactive_shell() { echo "shell $1"; }
"""
            run = subprocess.run(["bash", "-c", prelude + script +
                                  ("\nrun_hook" if mkinit else "") + "\necho mounted"],
                                 capture_output=True, timeout=10)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(b"stage-exec", run.stdout)
            self.assertIn(b"lock-unseal", run.stdout)
            self.assertNotIn(b"mounted", run.stdout)
            if mkinit:
                self.assertIn(b"shell --exec", run.stdout)
                self.assertLess(run.stdout.index(b"lock-unseal"),
                                run.stdout.index(b"shell --exec"))

    def test_staged_sw_decrypt_clears_verified_boot_cmdline_and_hooks(self):
        disk, plain, fsid = self.make_btrfs_disk()
        self.seed_fake_etc(fsid)
        self.enable(disk, "sw")
        self.execute()
        uuid = self.luks_uuid(disk)
        cmdline_path = self.path("rootfs/etc/kernel/cmdline")
        self.write(cmdline_path,
                   f"quiet aurora.sep.luks.uuid={uuid} aurora.sep.luks.name=root root=UUID={fsid}\n".encode())
        self.stage("disable-root", disk)
        self.execute()
        cmdline = self.read_bytes(cmdline_path).decode()
        self.assertNotIn("aurora.sep.luks.uuid=", cmdline)
        self.assertNotIn("aurora.sep.luks.name=", cmdline)
        self.assertIn(f"root=UUID={fsid}", cmdline)
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
        self.verify_btrfs_image(disk, len(plain))

        # Both dracut and mkinitcpio hooks must clear luks_uuid after action=disable-root
        # so they neither stall waiting for the removed LUKS UUID nor fail boot.
        initrd = os.path.join(HERE, "..", "initrd")
        fake_cmdline = self.write(
            "fake-cmdline",
            f"aurora.sep.luks.uuid={uuid} aurora.sep.luks.name=root root=UUID={fsid}\n".encode(),
        )
        os.makedirs(os.path.dirname(self.conf), exist_ok=True)
        self.write(self.conf, b"action=disable-root\n")
        for path, mkinit in (
            (os.path.join(initrd, "dracut/90aurora-sep-luks/aurora-sep-luks-open.sh"), False),
            (os.path.join(initrd, "mkinitcpio/hooks/aurora-sep-luks"), True),
        ):
            with self.subTest(hook=os.path.basename(path)):
                script = self.read_bytes(path).decode()
                script = script.replace("/proc/cmdline", fake_cmdline).replace(
                    "/run/aurora-sep-boot", self.path("mount")).replace("/boot", self.boot_dir)
                prelude = """
modprobe() { :; }
udevadm() { :; }
aurora-sep-luks() { echo "call:$1"; return 0; }
launch_interactive_shell() { echo "shell:$1"; return 1; }
"""
                run = subprocess.run(["bash", "-c", prelude + script +
                                      ("\nrun_hook" if mkinit else "") + "\necho ok"],
                                     capture_output=True, timeout=10)
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                lines = run.stdout.decode().splitlines()
                self.assertIn("call:stage-exec", lines)
                self.assertIn("call:lock-unseal", lines)
                self.assertNotIn("call:open", lines)
                self.assertIn("ok", lines)

    def test_stage_exec_refuses_policy_token_only_unlock(self):
        # Unsigned stage.conf must NEVER decrypt a PIN-free SEP-enrolled disk without passphrase.
        for mode in ("ans", "sw"):
            with self.subTest(mode=mode):
                disk, plain, _ = self.make_btrfs_disk()
                self.enable(disk, mode)
                self.execute()
                self.run_tool("enroll", "--banks", "default",
                              "--key-file", self.pass_file, disk)
                # Confirm PIN-free policy autounlock works for `open`.
                self.run_tool("open", "--no-fallback", "--test", disk)

                before = self.read_bytes(disk)
                self.stage("disable-root", disk)
                calls_path = os.path.join(self.mock, "calls")
                if os.path.exists(calls_path):
                    os.unlink(calls_path)
                self.run_tool("stage-exec", "--boot-dir", self.boot_dir,
                              "--no-initramfs", want=3)
                self.assertTrue(os.path.isfile(self.conf))
                self.assertEqual(self.read_bytes(disk), before)
                if os.path.exists(calls_path):
                    self.assertNotIn(b"policy-unseal", self.read_bytes(calls_path))
                # With an explicit key-file, staged decrypt succeeds cleanly.
                self.execute()
                self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
                self.verify_btrfs_image(disk, len(plain))

    def test_staged_job_passphrase_without_a_controlling_terminal(self):
        """mkinitcpio stage-exec runs on /dev/console without /dev/tty."""
        disk, plain, _ = self.make_btrfs_disk()
        self.enable(disk, "sw")
        self.execute()
        self.stage("disable-root", disk)

        tty, theirs = pty.openpty()
        self.addCleanup(os.close, tty)
        run = subprocess.Popen(
            [TOOL, "stage-exec", "--boot-dir", self.boot_dir, "--root-dir", self.root_dir,
             "--no-initramfs"],
            stdin=theirs, stdout=theirs, stderr=theirs, start_new_session=True,
            env=self.tool_env(),
        )
        os.close(theirs)
        said = b""
        deadline = os.times().elapsed + 15
        while b"Passphrase: " not in said:
            rem = deadline - os.times().elapsed
            if rem <= 0 or not select.select([tty], [], [], rem)[0]:
                break
            try:
                chunk = os.read(tty, 4096)
            except OSError as exc:
                if exc.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            said += chunk
        if b"Passphrase: " in said:
            self.assertFalse(termios.tcgetattr(tty)[3] & termios.ECHO)
            os.write(tty, b"correct-horse-battery-staple\n")
            while select.select([tty], [], [], 30)[0]:
                try:
                    chunk = os.read(tty, 4096)
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                said += chunk
        self.assertEqual(run.wait(timeout=60), 0, said)
        self.assertTrue(termios.tcgetattr(tty)[3] & termios.ECHO)
        self.assertNotIn(b"battery-staple", said)
        self.assertFalse(os.path.exists(self.conf))
        self.assertEqual(self.read_bytes(disk)[:len(plain)], plain)
        self.verify_btrfs_image(disk, len(plain))


if __name__ == "__main__":
    unittest.main()
