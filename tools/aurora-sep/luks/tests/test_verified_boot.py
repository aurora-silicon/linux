# SPDX-License-Identifier: GPL-2.0-only
"""Tests for native SEP verified-boot LUKS2 autounlock and safe non-quote TPM2 PCR aliases."""

import hashlib
import json
import os
import pty
import re
import select
import shutil
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
LUKS_DIR = os.path.dirname(HERE)
TOOL = os.path.join(HERE, "aurora-sep-luks-mock")
PBKDF = ["--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000"]
MIB = 1 << 20

MBL_HEADER_LEN = 88
MBL_ENTRY_LEN = 128


def recompute_mbl_csr(mbl: bytes) -> bytes:
    """Recompute AURMBL01 CSR digest matching drivers/soc/apple/handoff.rs."""
    assert len(mbl) >= MBL_HEADER_LEN
    assert (len(mbl) - MBL_HEADER_LEN) % MBL_ENTRY_LEN == 0
    buf = bytearray(mbl)
    n = (len(buf) - MBL_HEADER_LEN) // MBL_ENTRY_LEN
    hashes = bytearray()
    for i in range(n):
        e = buf[MBL_HEADER_LEN + i * MBL_ENTRY_LEN:MBL_HEADER_LEN + (i + 1) * MBL_ENTRY_LEN]
        name_raw = e[64:128]
        nul = name_raw.index(0)
        ev = b"AURORA-MBL-V1\x00" + bytes(e[4:12]) + bytes(name_raw[:nul + 1]) + bytes(e[16:64])
        hashes.extend(hashlib.sha384(ev).digest())
    csr = hashlib.sha384(bytes(hashes)).digest()
    buf[40:88] = csr
    return bytes(buf)


def tamper_mbl_event(mbl: bytes, event_type: int, new_digest: bytes | None = None) -> bytes:
    """Flip one bit (or set exact SHA-384) of an AURMBL01 event and update CSR."""
    buf = bytearray(mbl)
    n = (len(buf) - MBL_HEADER_LEN) // MBL_ENTRY_LEN
    found = False
    for i in range(n):
        off = MBL_HEADER_LEN + i * MBL_ENTRY_LEN
        ty = struct.unpack_from("<I", buf, off + 4)[0]
        if ty == event_type:
            if new_digest is None:
                buf[off + 16] ^= 0x01
            else:
                assert len(new_digest) == 48
                buf[off + 16:off + 64] = new_digest
            found = True
    assert found, f"event type {event_type} not in MBL"
    return recompute_mbl_csr(bytes(buf))


class VerifiedBootTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="aurora-sep-vb-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.mock = os.path.join(self.dir, "mock")
        os.mkdir(self.mock)
        self.pass_file = self.write("pass", b"correct horse battery staple")

    def path(self, name: str) -> str:
        return os.path.join(self.dir, name)

    def mock_path(self, name: str) -> str:
        return os.path.join(self.mock, name)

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

    def run_tool(self, *args, want: int = 0, stdin: bytes = b"") -> subprocess.CompletedProcess:
        run = subprocess.run(
            [TOOL, *args],
            input=stdin,
            capture_output=True,
            timeout=60,
            start_new_session=True,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run.returncode, want, (args, run.stdout.decode(), run.stderr.decode()))
        return run

    def at_a_terminal(self, *args):
        pid, tty = pty.fork()
        if not pid:
            os.environ["MOCK_DIR"] = self.mock
            os.execv(TOOL, [TOOL, *args])
        self.addCleanup(os.close, tty)
        return pid, tty

    def read_bytes(self, path: str) -> bytes:
        with open(path, "rb") as f:
            return f.read()

    def format_ans(self, disk: str) -> None:
        self.run_tool(
            "format", "--experimental", "--yes", "--pbkdf2-iterations", "1000",
            "--key-file", self.pass_file, disk,
        )

    def format_sw(self, disk: str) -> None:
        run = subprocess.run(
            [
                "cryptsetup", "luksFormat", "--type", "luks2", "--batch-mode",
                "--sector-size", "4096", "--cipher", "aes-xts-plain64",
                "--key-size", "512", *PBKDF, "--key-file", self.pass_file, disk,
            ],
            capture_output=True,
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))

    def dump_luks_json(self, disk: str) -> dict:
        with open(disk, "rb") as f:
            hdr = f.read(4096)
            size = struct.unpack(">Q", hdr[8:16])[0]
            area = f.read(size - 4096)
        return json.loads(area.split(b"\0", 1)[0])

    def read_mbl(self) -> bytes:
        with open(self.mock_path("sep-mbl"), "rb") as f:
            return f.read()

    def write_mbl(self, data: bytes) -> None:
        with open(self.mock_path("sep-mbl"), "wb") as f:
            f.write(data)

    def touch_mock(self, name: str, data: bytes = b"") -> str:
        p = self.mock_path(name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def remove_mock(self, name: str) -> None:
        p = self.mock_path(name)
        if os.path.exists(p):
            os.unlink(p)

    def test_ans_enroll_and_autounlock(self):
        disk = self.new_disk("ans.img")
        self.format_ans(disk)

        res = self.run_tool("enroll", "--key-file", self.pass_file, disk)
        self.assertIn("enrolled ANS volume token", res.stderr.decode())

        status = self.run_tool("status", disk).stdout.decode()
        self.assertIn("verified:  1 SEP policy token(s)", status)

        pstatus = self.run_tool("policy-status", disk).stdout.decode()
        self.assertIn("handoff:     active, CSR locked", pstatus)
        self.assertIn("tpm2-quotes: disabled", pstatus)
        self.assertIn("status=MATCH", pstatus)

        # Zero-prompt autounlock (no --key-file, no stdin).
        self.run_tool("open", "--no-fallback", "--test", disk)
        self.run_tool("open", "--no-fallback", disk, "ansvol")
        self.assertTrue(os.path.exists(self.mock_path("map-ansvol")))
        self.run_tool("close", "ansvol")

    def test_sw_luks2_enroll_and_autounlock(self):
        disk = self.new_disk("sw.img")
        self.format_sw(disk)

        # Plain stock SW LUKS2 without SEP tokens must remain refused.
        refused = self.run_tool("open", "--test", "--key-file", self.pass_file, disk, want=1)
        self.assertIn("not a Secure Enclave volume; use cryptsetup", refused.stderr.decode())

        # Enroll native SEP verified-boot policy onto SW LUKS2.
        res = self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file, disk)
        self.assertIn("enrolled SW LUKS2 volume token", res.stderr.decode())

        status = self.run_tool("status", disk).stdout.decode()
        self.assertIn("software dm-crypt", status)
        self.assertIn("verified:  1 SEP policy token(s)", status)

        # Autounlock SW LUKS2 with zero prompt!
        self.run_tool("open", "--no-fallback", "--test", disk)
        self.run_tool("open", "--no-fallback", disk, "swvol")
        self.assertTrue(os.path.exists(self.mock_path("map-swvol")))

        # Passphrase fallback via --key-file also works on SEP-enrolled SW LUKS2.
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)

    def test_safe_tpm2_pcr_translations_and_rejections(self):
        disk = self.new_disk("pcr.img")
        self.format_ans(disk)

        # Safe non-quote TPM2 PCRs with systemd-cryptenroll '+' syntax.
        res = self.run_tool(
            "enroll", "--pcrs", "0+2+4+7+9+12", "--key-file", self.pass_file, disk,
        )
        err = res.stderr.decode()
        self.assertIn('translated safe non-quote TPM2 PCRs "0+2+4+7+9+12"', err)
        for bank in ("stage1", "stage2", "uboot", "dtb", "kernel",
                     "initramfs", "cmdline", "secboot", "uki", "local-policy"):
            self.assertIn(bank, err)
        self.run_tool("open", "--no-fallback", "--test", disk)

        # Unsupported PCRs must be cleanly rejected without creating a token.
        for bad_pcr in ("1", "3", "5", "8", "15", "23", "0+14", "quote"):
            out = self.run_tool(
                "enroll", "--pcrs", bad_pcr, "--key-file", self.pass_file, disk, want=2,
            )
            self.assertTrue(
                "no faithful native SEP equivalent" in out.stderr.decode()
                or "invalid PCR" in out.stderr.decode(),
                out.stderr.decode(),
            )

        # Quote/certify keywords in --banks are explicitly rejected.
        for bad_bank in ("quote", "certify", "ek", "aik"):
            out = self.run_tool(
                "enroll", "--banks", bad_bank, "--key-file", self.pass_file, disk, want=2,
            )
            self.assertIn("TPM2_Quote/Certify are excluded", out.stderr.decode())

    def test_every_bank_tamper_fails_closed_with_passphrase_and_recovery_fallback(self):
        disk = self.new_disk("tamper.img")
        self.format_sw(disk)

        res = self.run_tool(
            "enroll", "--banks", "all", "--require-enforcing", "--recovery-key",
            "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk,
        )
        rk = res.stdout.decode().strip()
        self.assertRegex(rk, r"^([0-9a-f]{8}-){7}[0-9a-f]{8}$")
        rk_file = self.write("rk", rk.encode())

        # Baseline clean boot opens automatically.
        self.run_tool("open", "--no-fallback", "--test", disk)
        orig_mbl = self.read_mbl()

        # 1. Single-bit tamper in EVERY AURMBL01 event type 1..=9 must fail closed.
        for ev_type in range(1, 10):
            self.write_mbl(tamper_mbl_event(orig_mbl, ev_type))
            fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
            self.assertIn("boot measurement mismatch", fail.stderr.decode())
            # Passphrase and recovery key fallback still open the volume.
            self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
            self.run_tool("open", "--test", "--key-file", rk_file, disk)
        self.write_mbl(orig_mbl)

        # 2. Tamper SEP LocalPolicy (pnon) digest.
        orig_pnon = self.read_bytes(self.mock_path("sep-pnon-digest"))
        bad_pnon = bytearray(orig_pnon)
        bad_pnon[0] ^= 0x80
        self.touch_mock("sep-pnon-digest", bytes(bad_pnon))
        self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.run_tool("open", "--test", "--key-file", rk_file, disk)
        self.touch_mock("sep-pnon-digest", orig_pnon)

        # 3. Foreign OS installation UUID (same Mac, different OS install -> EXDEV).
        orig_uuid = self.read_bytes(self.mock_path("sep-os-uuid"))
        self.touch_mock("sep-os-uuid", bytes([0xfe] * 16))
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("different OS installation UUID", fail.stderr.decode())
        self.touch_mock("sep-os-uuid", orig_uuid)

        # 4. Unlocked CSR handoff.
        self.touch_mock("sep-csr-unlocked")
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("CSR unlocked", fail.stderr.decode())
        self.remove_mock("sep-csr-unlocked")

        # 5. Missing Aura handoff.
        self.touch_mock("sep-no-handoff")
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("no Aura SEP measured-boot handoff", fail.stderr.decode())
        self.remove_mock("sep-no-handoff")

        # 6. Non-enforcing (audit) boot under --require-enforcing.
        self.touch_mock("sep-not-enforcing")
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("non-enforcing boot", fail.stderr.decode())
        self.remove_mock("sep-not-enforcing")

        # 7. Foreign Mac (SEP UID silicon rotated -> oecd decryption fails).
        orig_uid = self.read_bytes(self.mock_path("uid"))
        self.touch_mock("uid", bytes([0x5a] * 32))
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("another Mac", fail.stderr.decode())
        # SW LUKS2 passphrase & recovery key still open on another machine!
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
        self.run_tool("open", "--test", "--key-file", rk_file, disk)
        self.touch_mock("uid", orig_uid)

        # Clean state restores autounlock.
        self.run_tool("open", "--no-fallback", "--test", disk)

    def test_pin_gated_policy_and_tty_fallback(self):
        disk = self.new_disk("pin.img")
        self.format_ans(disk)
        pin_good = self.write("pin_good", b"246810\n")
        pin_bad = self.write("pin_bad", b"999999\n")

        self.run_tool(
            "enroll", "--banks", "default", "--pin-file", pin_good,
            "--key-file", self.pass_file, disk,
        )

        # Missing PIN fails closed.
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("PIN required", fail.stderr.decode())

        # Wrong PIN fails closed.
        fail = self.run_tool("open", "--no-fallback", "--pin-file", pin_bad, "--test", disk, want=4)
        self.assertIn("wrong PIN", fail.stderr.decode())

        # Right PIN + valid boot unlocks.
        self.run_tool("open", "--no-fallback", "--pin-file", pin_good, "--test", disk)

        # Right PIN + tampered kernel STILL fails closed!
        orig_mbl = self.read_mbl()
        self.write_mbl(tamper_mbl_event(orig_mbl, 5))
        self.run_tool("open", "--no-fallback", "--pin-file", pin_good, "--test", disk, want=4)

        # Interactive PTY fallback on tampered boot goes straight to Passphrase: (no spurious PIN prompt).
        pid, tty = self.at_a_terminal("open", "--test", disk)
        buf = b""
        while b"Passphrase: " not in buf:
            r, _, _ = select.select([tty], [], [], 10)
            self.assertTrue(r, buf)
            buf += os.read(tty, 4096)
        self.assertNotIn(b"SEP Policy PIN:", buf)
        os.write(tty, b"correct horse battery staple\n")
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), 0, buf)

        # Restore clean boot and verify interactive SEP Policy PIN prompt unlocks without Passphrase:.
        self.write_mbl(orig_mbl)
        pid2, tty2 = self.at_a_terminal("open", "--test", disk)
        buf = b""
        while b"SEP Policy PIN: " not in buf:
            r, _, _ = select.select([tty2], [], [], 10)
            self.assertTrue(r, buf)
            buf += os.read(tty2, 4096)
        os.write(tty2, b"246810\n")
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid2, 0)[1]), 0, buf)
        self.assertNotIn(b"Passphrase:", buf)

    def test_kernel_upgrade_reseal_predict_and_prune_stale(self):
        disk = self.new_disk("upgrade.img")
        self.format_ans(disk)

        # Enroll on boot v1.
        self.run_tool(
            "enroll", "--banks", "default,local-policy", "--require-enforcing",
            "--key-file", self.pass_file, disk,
        )
        orig_mbl = self.read_mbl()

        # Stage new v2 boot artifacts and pre-seal BEFORE reboot (no --key-file: uses live v1 token!).
        k_v2 = self.write("vmlinuz-v2", b"linux-kernel-v2-image-bytes")
        i_v2 = self.write("initramfs-v2.img", b"initramfs-v2-cpio-bytes")
        d_v2 = self.write("apple-v2.dtb", b"device-tree-v2-blob")
        cmd_v2 = "root=/dev/mapper/root ro quiet"
        uki_v2_hash = hashlib.sha384(b"uki-v2-image").digest()

        res = self.run_tool(
            "reseal",
            "--predict-kernel", k_v2,
            "--predict-initramfs", i_v2,
            "--predict-dtb", d_v2,
            "--predict-cmdline", cmd_v2,
            "--predict-uki", "sha384:" + uki_v2_hash.hex(),
            disk,
        )
        err = res.stderr.decode()
        self.assertIn("resealed ANS volume token", err)
        self.assertIn("predicted", err)
        self.assertIn("enforcing=required", err)

        # On boot v1, policy-status shows 1 MATCH (v1) + 1 MISMATCH (v2), and boot v1 still opens!
        ps1 = self.run_tool("policy-status", disk).stdout.decode()
        self.assertEqual(ps1.count("status=MATCH"), 1, ps1)
        self.assertEqual(ps1.count("status=MISMATCH"), 1, ps1)
        self.run_tool("open", "--no-fallback", "--test", disk)

        # Simulate reboot into v2.
        mbl_v2 = orig_mbl
        mbl_v2 = tamper_mbl_event(mbl_v2, 4, hashlib.sha384(self.read_bytes(d_v2)).digest())
        mbl_v2 = tamper_mbl_event(mbl_v2, 5, hashlib.sha384(self.read_bytes(k_v2)).digest())
        mbl_v2 = tamper_mbl_event(mbl_v2, 6, hashlib.sha384(self.read_bytes(i_v2)).digest())
        mbl_v2 = tamper_mbl_event(mbl_v2, 7, hashlib.sha384(cmd_v2.encode()).digest())
        mbl_v2 = tamper_mbl_event(mbl_v2, 9, uki_v2_hash)
        self.write_mbl(mbl_v2)

        # Boot v2 opens automatically via predicted token!
        ps2 = self.run_tool("policy-status", disk).stdout.decode()
        self.assertEqual(ps2.count("status=MATCH"), 1, ps2)
        self.assertEqual(ps2.count("status=MISMATCH"), 1, ps2)
        self.run_tool("open", "--no-fallback", "--test", disk)

        # Prune stale v1 token on v2 boot (again without --key-file).
        prune_res = self.run_tool("reseal", "--prune-stale", disk)
        self.assertIn("pruned 1 stale SEP policy token(s)", prune_res.stderr.decode())

        ps3 = self.run_tool("policy-status", disk).stdout.decode()
        self.assertEqual(ps3.count("status=MISMATCH"), 0, ps3)
        self.assertGreaterEqual(ps3.count("status=MATCH"), 1, ps3)
        self.run_tool("open", "--no-fallback", "--test", disk)
        # Original passphrase keyslot stays intact.
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)

    def test_recovery_key_and_unenroll_last_keyslot_safety(self):
        disk = self.new_disk("unenroll.img")
        self.format_ans(disk)

        # Standalone recovery-key enrollment.
        rk_res = self.run_tool(
            "recovery-key", "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk,
        )
        rk = rk_res.stdout.decode().strip()
        self.assertRegex(rk, r"^([0-9a-f]{8}-){7}[0-9a-f]{8}$")
        rk_file = self.write("rk2", rk.encode())
        self.run_tool("open", "--test", "--key-file", rk_file, disk)

        # Enroll two verified tokens.
        self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file, disk)
        self.run_tool("enroll", "--banks", "all", "--key-file", self.pass_file, disk)
        meta = self.dump_luks_json(disk)
        ver_ids = [
            int(k) for k, v in meta["tokens"].items()
            if v.get("type") == "aurora-sep-verified"
        ]
        self.assertEqual(len(ver_ids), 2)

        # Remove one token by ID.
        self.run_tool("unenroll", "--token", str(ver_ids[0]), disk)
        meta = self.dump_luks_json(disk)
        self.assertNotIn(str(ver_ids[0]), meta["tokens"])
        self.assertIn(str(ver_ids[1]), meta["tokens"])

        # Remove recovery token via unenroll --token, then remove passphrase slot via luksRemoveKey.
        rk_ids = [
            int(k) for k, v in meta["tokens"].items()
            if v.get("type") == "aurora-sep-recovery"
        ]
        self.assertEqual(len(rk_ids), 1)
        self.run_tool("unenroll", "--token", str(rk_ids[0]), disk)

        run = subprocess.run(
            ["cryptsetup", "luksRemoveKey", "--batch-mode", "--key-file", self.pass_file, disk],
            capture_output=True, timeout=60,
        )
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))

        # Now unenroll MUST refuse removing the last active keyslot!
        ref1 = self.run_tool("unenroll", "--all", disk, want=1)
        self.assertIn("refusing to remove the last active keyslot", ref1.stderr.decode())
        ref2 = self.run_tool("unenroll", "--token", str(ver_ids[1]), disk, want=1)
        self.assertIn("refusing to remove the last active keyslot", ref2.stderr.decode())
        # Volume still unlocks!
        self.run_tool("open", "--no-fallback", "--test", disk)

        # Add a recovery key back, then unenroll --all succeeds!
        self.run_tool("recovery-key", "--pbkdf2-iterations", "1000", disk)
        self.run_tool("unenroll", "--all", disk)
        meta = self.dump_luks_json(disk)
        ver_after = [v for v in meta["tokens"].values() if v.get("type") == "aurora-sep-verified"]
        self.assertEqual(ver_after, [])

    def test_initrd_hooks_syntax_and_install(self):
        bash_scripts = [
            os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/module-setup.sh"),
            os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks-open.sh"),
            os.path.join(LUKS_DIR, "initrd/mkinitcpio/install/aurora-sep-luks"),
        ]
        for script in bash_scripts:
            run = subprocess.run(["bash", "-n", script], capture_output=True, timeout=30)
            self.assertEqual(run.returncode, 0, (script, run.stderr.decode()))

        mk_hook = os.path.join(LUKS_DIR, "initrd/mkinitcpio/hooks/aurora-sep-luks")
        run = subprocess.run(["sh", "-n", mk_hook], capture_output=True, timeout=30)
        self.assertEqual(run.returncode, 0, (mk_hook, run.stderr.decode()))

        dracut_open = self.read_bytes(bash_scripts[1]).decode()
        self.assertIn("aurora.sep.ans.uuid=", dracut_open)
        self.assertIn("aurora.sep.luks.uuid=", dracut_open)
        self.assertIn("--no-fallback", dracut_open)

        mk_text = self.read_bytes(mk_hook).decode()
        self.assertIn("aurora.sep.ans.uuid=", mk_text)
        self.assertIn("aurora.sep.luks.uuid=", mk_text)
        self.assertIn("modprobe -q apple_sep", mk_text)

        destdir = os.path.join(self.dir, "dest")
        run = subprocess.run(
            ["make", "-C", LUKS_DIR, f"DESTDIR={destdir}", "install", "install-initrd"],
            capture_output=True, timeout=60,
        )
        self.assertEqual(run.returncode, 0, (run.stdout.decode(), run.stderr.decode()))
        for rel in (
            "usr/bin/aurora-sep-luks",
            "usr/lib/dracut/modules.d/90aurora-sep-luks/module-setup.sh",
            "usr/lib/dracut/modules.d/90aurora-sep-luks/aurora-sep-luks-open.sh",
            "usr/lib/dracut/modules.d/90aurora-sep-luks/aurora-sep-luks.service",
            "usr/lib/initcpio/install/aurora-sep-luks",
            "usr/lib/initcpio/hooks/aurora-sep-luks",
        ):
            self.assertTrue(os.path.exists(os.path.join(destdir, rel)), rel)


if __name__ == "__main__":
    unittest.main()
