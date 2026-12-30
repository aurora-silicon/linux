# SPDX-License-Identifier: GPL-2.0-only
"""Tests for native SEP verified-boot LUKS2 autounlock and safe non-quote TPM2 PCR aliases."""

import base64
import errno
import hashlib
import hmac
import json
import os
import pty
import re
import select
import shutil
import signal
import struct
import subprocess
import tempfile
import termios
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


def select_events(mbl, events):
    buf = bytearray(mbl[:MBL_HEADER_LEN])
    for index, (event_type, name) in enumerate(events):
        offset = MBL_HEADER_LEN + (event_type - 1) * MBL_ENTRY_LEN
        entry = bytearray(mbl[offset:offset + MBL_ENTRY_LEN])
        struct.pack_into("<I", entry, 0, index)
        entry[64:] = name.encode().ljust(64, b"\0")
        buf.extend(entry)
    struct.pack_into("<I", buf, 12, len(events))
    struct.pack_into("<I", buf, 20, len(buf))
    return recompute_mbl_csr(buf)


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

    def at_a_terminal(self, *args, program=TOOL):
        pid, tty = pty.fork()
        if not pid:
            os.environ["MOCK_DIR"] = self.mock
            os.execv(program, [program, *args])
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

        # Plain stock SW LUKS2 without SEP tokens refuses --no-fallback,
        # while passphrase fallback via --key-file succeeds.
        refused = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("no SEP verified-boot policy tokens enrolled", refused.stderr.decode())
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)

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

    def policies(self, disk):
        return [t for t in self.dump_luks_json(disk)["tokens"].values()
                if t["type"] == "aurora-sep-verified"]

    def test_reseal_keeps_pin_until_explicitly_dropped(self):
        pin = self.write("pin", b"246810\n")
        wrong = self.write("wrong", b"incorrect\n")
        for fmt in (self.format_ans, self.format_sw):
            with self.subTest(fmt=fmt.__name__):
                disk = self.new_disk(fmt.__name__)
                fmt(disk)
                self.run_tool("enroll", "--pin-file", pin, "--require-enforcing",
                              "--key-file", self.pass_file, disk)
                original = self.dump_luks_json(disk)
                for args in ([], ["--key-file", self.pass_file, "--banks", "kernel"],
                             ["--pin-file", wrong, "--key-file", self.pass_file]):
                    self.run_tool("reseal", *args, disk, want=4)
                    self.assertEqual(self.dump_luks_json(disk), original)
                self.run_tool("open", "--no-fallback", "--test", disk, want=4)

                result = self.run_tool("reseal", "--pin-file", pin, disk)
                self.assertIn(b"pin=yes", result.stderr)
                policies = self.policies(disk)
                self.assertEqual(len(policies), 2)
                self.assertTrue(all(t["pin"] and t["require_enforcing"] for t in policies))
                self.assertNotEqual(policies[0]["pin_salt"], policies[1]["pin_salt"])
                self.run_tool("open", "--no-fallback", "--test", disk, want=4)
                self.run_tool("open", "--no-fallback", "--pin-file", pin, "--test", disk)
                self.run_tool("enroll", "--drop-pin", disk, want=2)
                self.run_tool("reseal", "--drop-pin", "--pin-file", pin, disk, want=2)
                dropped = self.run_tool("reseal", "--drop-pin", "--key-file", self.pass_file, disk)
                self.assertIn(b"pin=no", dropped.stderr)
                self.run_tool("open", "--no-fallback", "--test", disk)

    def test_reseal_checks_the_inherited_pin_even_with_other_live_tokens(self):
        disk = self.new_disk()
        self.format_sw(disk)
        old_pin = self.write("old", b"first pin")
        pin = self.write("current", b"second pin")
        for args in ([], ["--pin-file", old_pin], ["--pin-file", pin]):
            self.run_tool("enroll", "--key-file", self.pass_file, *args, disk)
        self.run_tool("reseal", "--pin-file", old_pin, disk, want=4)
        self.assertEqual(len(self.policies(disk)), 3)
        self.run_tool("reseal", "--pin-file", pin, disk)
        self.assertEqual(len(self.policies(disk)), 4)

    def test_old_pin_format_requires_reenrollment(self):
        disk = self.new_disk()
        self.format_sw(disk)
        pin = self.write("pin", b"246810")
        self.run_tool("enroll", "--key-file", self.pass_file, "--pin-file", pin, disk)
        token, = self.policies(disk)
        token["version"] = 1
        legacy = self.write("legacy.json", json.dumps(token).encode())
        subprocess.run(["cryptsetup", "token", "import", "--token-id", "0",
                        "--token-replace", "--json-file", legacy, disk],
                       check=True, capture_output=True, timeout=30)
        self.assertIn(b"reenrollment", self.run_tool("policy-status", disk).stdout)
        result = self.run_tool("open", "--test", "--no-fallback", "--pin-file", pin,
                               disk, want=4)
        self.assertIn(b"reenrollment", result.stderr)
        self.run_tool("reseal", "--key-file", self.pass_file, disk, want=4)
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
        self.run_tool("enroll", "--key-file", self.pass_file, "--pin-file", pin, disk)
        self.run_tool("unenroll", "--token", "0", disk)
        self.run_tool("open", "--test", "--no-fallback", "--pin-file", pin, disk)

    def test_pin_reseal_prediction_and_stdin(self):
        disk = self.new_disk()
        self.format_sw(disk)
        pin = b"correct pin\n"
        self.run_tool("enroll", "--key-file", self.pass_file, "--pin-file", "-", disk,
                      stdin=pin)
        digest = hashlib.sha384(b"next kernel").digest()
        self.run_tool("reseal", "--banks", "kernel", "--pin-file", "-",
                      "--predict-kernel", "sha384:" + digest.hex(), disk, stdin=pin)
        self.write_mbl(tamper_mbl_event(self.read_mbl(), 5, digest))
        self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.run_tool("open", "--no-fallback", "--test", "--pin-file", "-", disk, stdin=pin)
        self.run_tool("reseal", "--prune-stale", "--pin-file", "-", disk, stdin=pin)
        self.assertTrue(all(t["pin"] for t in self.policies(disk)))
        self.run_tool("open", "--no-fallback", "--test", disk, want=4)

    def test_pin_keyslot_uses_both_inputs(self):
        pin = b"correct pin"
        for fmt in (self.format_ans, self.format_sw):
            with self.subTest(fmt=fmt.__name__):
                disk = self.new_disk(fmt.__name__)
                fmt(disk)
                self.run_tool("enroll", "--key-file", self.pass_file, "--pin-file", "-", disk,
                              stdin=pin)
                token, = self.policies(disk)
                self.assertEqual(token["version"], 2)
                # Observe the mock's authenticated plaintext before the kernel tag check.
                capture = self.touch_mock("capture-policy-payload")
                self.run_tool("open", "--no-fallback", "--test", disk, want=4)
                payload = self.read_bytes(capture)
                self.assertEqual(payload[:8], b"AURSEPP1")
                secret = payload[136:]
                self.assertEqual(len(secret), 32)
                key = hashlib.pbkdf2_hmac("sha256", pin, base64.b64decode(token["pin_salt"]),
                                          token["pin_iterations"])
                expected = hmac.digest(key, b"AURORA-SEP-LUKS-KEYSLOT-V2\0" + secret, "sha256")
                self.assertNotIn(key, payload)
                self.assertNotIn(expected, payload)
                # Exercise the actual LUKS keyslot independently of SEP policy unseal.
                for material, status in ((secret, 3), (key, 3), (expected, 0)):
                    keyfile = self.write("candidate", material.hex().encode())
                    self.run_tool("open", "--test", "--key-file", keyfile, disk, want=status)

    def test_missing_banks_reject_explicit_inherited_and_predicted_policies(self):
        disk = self.new_disk()
        self.format_sw(disk)
        self.run_tool("enroll", "--banks", "kernel,initramfs,cmdline",
                      "--key-file", self.pass_file, disk)
        original = self.dump_luks_json(disk)
        self.write_mbl(select_events(self.read_mbl(), [(1, "stage1-info"), (8, "secboot-policy")]))
        self.remove_mock("calls")
        for command in ("enroll", "reseal"):
            for args in (["--banks", "kernel,initramfs,cmdline"], ["--banks", "default,kernel"],
                         ["--banks", "boot"], ["--banks", "all"], ["--pcrs", "9"]):
                res = self.run_tool(command, *args, "--key-file", self.pass_file, disk, want=4)
                self.assertIn(b"not measured", res.stderr)
            for bank in ("kernel", "initramfs", "cmdline", "uki", "dtb"):
                res = self.run_tool(command, "--banks", "csr", "--predict-" + bank,
                                    "sha384:" + "aa" * 48, disk, want=4)
                self.assertIn(b"did not measure " + bank.encode(), res.stderr)
        self.run_tool("reseal", "--key-file", self.pass_file, disk, want=4)
        self.assertNotIn(b"policy-seal\n", self.read_bytes(self.mock_path("calls")))
        self.assertEqual(self.dump_luks_json(disk), original)
        self.assertIn(b"status=MISMATCH", self.run_tool("policy-status", disk).stdout)
        self.run_tool("open", "--no-fallback", "--test", disk, want=4)

    def test_unavailable_anchors_require_explicit_omission_or_defaults(self):
        disk = self.new_disk()
        self.format_sw(disk)
        self.touch_mock("sep-no-pnon")
        self.touch_mock("sep-no-os-uuid")
        for bank in ("local-policy", "os-uuid"):
            res = self.run_tool("enroll", "--banks", "default," + bank,
                                "--key-file", self.pass_file, disk, want=4)
            self.assertIn(bank.encode(), res.stderr)
        result = self.run_tool("enroll", "--key-file", self.pass_file, disk)
        self.assertIn(b"local-policy,os-uuid", result.stderr)
        token, = self.policies(disk)
        self.assertNotIn("local-policy", token["banks"])
        self.assertNotIn("os-uuid", token["banks"])
        self.run_tool("open", "--no-fallback", "--test", disk)

    def test_default_banks_warn_on_uboot_and_refuse_linux_prediction(self):
        disk = self.new_disk()
        self.format_ans(disk)
        self.run_tool("policy-status")
        self.write_mbl(select_events(self.read_mbl(), [
            (4, "dtb"), (5, "kernel"), (2, "prev-stage-0"), (1, "stage1-info"),
            (8, "secboot-policy"),
        ]))
        for args in ([], ["--banks", "default"]):
            result = self.run_tool("enroll", *args, "--key-file", self.pass_file, disk)
            self.assertIn(b"not measured by this boot and not protected", result.stderr)
            self.assertIn(b"uboot,initramfs,cmdline,uki", result.stderr)
            self.assertIn(b"U-Boot", result.stderr)
        for token in self.policies(disk):
            self.assertEqual(set(token["banks"]) - {"local-policy"},
                             {"dtb", "kernel", "stage1", "stage2", "secboot", "os-uuid"})
        self.run_tool("open", "--no-fallback", "--test", disk)
        res = self.run_tool("reseal", "--predict-kernel", "sha384:" + "11" * 48, disk, want=4)
        self.assertIn(b"U-Boot", res.stderr)
        self.assertEqual(len(self.policies(disk)), 2)

    def test_prediction_requires_a_unique_selected_measurement(self):
        disk = self.new_disk()
        self.format_sw(disk)
        self.run_tool("policy-status")
        args = ["--predict-kernel", "sha384:" + "11" * 48, "--key-file", self.pass_file, disk]
        result = self.run_tool("enroll", "--banks", "dtb", *args, want=4)
        self.assertIn(b"does not cover kernel", result.stderr)
        self.write_mbl(select_events(self.read_mbl(), [(5, "vmlinuz"), (5, "vmlinuz-new")]))
        self.run_tool("enroll", *args, want=4)
        self.assertEqual(self.policies(disk), [])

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

        # Standalone recovery-key must not auto-unlock via policy token alone.
        self.run_tool("recovery-key", "--pbkdf2-iterations", "1000", disk, want=3)
        # Add a recovery key via enroll --recovery-key, then unenroll --all succeeds!
        self.run_tool("enroll", "--banks", "default", "--recovery-key",
                      "--pbkdf2-iterations", "1000", disk)
        self.run_tool("unenroll", "--all", disk)
        meta = self.dump_luks_json(disk)
        ver_after = [v for v in meta["tokens"].values() if v.get("type") == "aurora-sep-verified"]
        self.assertEqual(ver_after, [])

    def answer_pin(self, pid, tty):
        data = b""
        try:
            while b"SEP Policy PIN: " not in data:
                self.assertTrue(select.select([tty], [], [], 10)[0], data)
                data += os.read(tty, 4096)
            os.write(tty, b"246810\n")
            while True:
                self.assertTrue(select.select([tty], [], [], 10)[0], data)
                try:
                    block = os.read(tty, 4096)
                except OSError as exc:
                    if exc.errno != errno.EIO:
                        raise
                    break
                if not block:
                    break
                data += block
                self.assertNotIn(b"Passphrase: ", data)
                self.assertEqual(data.count(b"SEP Policy PIN: "), 1, data)
        except BaseException:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
            raise
        _, status = os.waitpid(pid, 0)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0, data)

    def test_interactive_reseal_and_initrd_pin_unlock(self):
        hooks = [
            ("dracut/90aurora-sep-luks/aurora-sep-luks-open.sh", "unlock_volume", "/bin/bash"),
            ("mkinitcpio/hooks/aurora-sep-luks", "_aurora_sep_unlock", "/bin/sh"),
        ]
        os.symlink(TOOL, self.path("aurora-sep-luks"))
        pin = self.write("pin", b"246810\n")
        for fmt in (self.format_ans, self.format_sw):
            disk = self.new_disk(fmt.__name__)
            fmt(disk)
            self.run_tool("enroll", "--key-file", self.pass_file, "--pin-file", pin, disk)
            self.answer_pin(*self.at_a_terminal("reseal", disk))
            self.assertEqual([t["pin"] for t in self.policies(disk)], [True, True])
            for hook, function, shell in hooks:
                with self.subTest(fmt=fmt.__name__, hook=hook):
                    # Run the hook's unlock function against a file-backed mock device.
                    script = self.read_bytes(os.path.join(LUKS_DIR, "initrd", hook)).decode()
                    start = script.index(function + "() {")
                    body = script[start:script.index("\n}", start) + 2]
                    body = body.replace("/dev/disk/by-uuid/", "$mockroot/")
                    body = body.replace("/dev/mapper/", "$mockroot/mapper/")
                    body = body.replace('-b "$dev"', '-f "$dev"')
                    name = function.strip("_") + fmt.__name__
                    cmd = 'mockroot=$1; PATH=$mockroot:$PATH; allow_discards=""\n' + body
                    cmd += f'\n{function} "$2" "$3" ""'
                    self.answer_pin(*self.at_a_terminal("-c", cmd, "hook", self.dir,
                                                        fmt.__name__, name, program=shell))
                    self.assertTrue(os.path.exists(self.mock_path("map-" + name)))
                    self.remove_mock("map-" + name)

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
        self.assertIn("--no-prompt", dracut_open)
        self.assertIn("keystore_only=1", dracut_open)
        self.assertIn("/dev/disk/by-id/aurora-sep-store", dracut_open)

        dracut_mod = self.read_bytes(bash_scripts[0]).decode()
        self.assertIn("omit_drivers=''", dracut_mod)
        self.assertIn("keystore_only:", dracut_mod)
        self.assertIn("64-aurora-sep-store.rules", dracut_mod)

        svc = self.read_bytes(
            os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks.service")
        ).decode()
        self.assertIn("Before=dracut-initqueue.service", svc)
        self.assertIn("TimeoutStartSec=infinity", svc)
        self.assertIn("KeyringMode=shared", svc)
        self.assertIn("plymouth-start.service", svc)
        self.assertIn("systemd-vconsole-setup.service", svc)

        mk_text = self.read_bytes(mk_hook).decode()
        self.assertIn("aurora.sep.ans.uuid=", mk_text)
        self.assertIn("aurora.sep.luks.uuid=", mk_text)
        self.assertIn("modprobe -q apple_sep keystore_only=1", mk_text)
        self.assertIn("/dev/disk/by-id/aurora-sep-store", mk_text)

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
            "usr/lib/dracut/modules.d/90aurora-sep-luks/64-aurora-sep-store.rules",
            "usr/lib/aurora-sep-luks/64-aurora-sep-store.rules",
            "usr/lib/initcpio/install/aurora-sep-luks",
            "usr/lib/initcpio/hooks/aurora-sep-luks",
        ):
            self.assertTrue(os.path.exists(os.path.join(destdir, rel)), rel)

    def test_conversions_and_recovery_key_never_use_policy_tokens(self):
        for fmt, action in ((self.format_ans, "--to-sw"), (self.format_sw, "--to-ans")):
            with self.subTest(action=action):
                disk = self.new_disk("conv-" + action.strip("-"))
                fmt(disk)
                self.run_tool("enroll", "--banks", "default",
                              "--key-file", self.pass_file, disk)
                self.run_tool("open", "--no-fallback", "--test", disk)

                before = self.read_bytes(disk)
                self.remove_mock("calls")
                extra = ["--experimental"] if action == "--to-ans" else []
                self.run_tool("migrate", action, *extra, "--yes", disk, want=3)
                self.assertEqual(self.read_bytes(disk), before)
                self.run_tool("recovery-key", "--pbkdf2-iterations", "1000", disk, want=3)
                self.assertEqual(self.read_bytes(disk), before)
                if os.path.exists(self.mock_path("calls")):
                    self.assertNotIn(b"policy-unseal", self.read_bytes(self.mock_path("calls")))

    def test_one_way_unseal_latch_cli_reseal_and_hooks(self):
        disk = self.new_disk("latch-plain.img")
        self.format_ans(disk)
        self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file, disk)

        pin_disk = self.new_disk("latch-pin.img")
        self.format_sw(pin_disk)
        pin_file = self.write("latch_pin", b"246810\n")
        self.run_tool("enroll", "--banks", "default", "--pin-file", pin_file,
                      "--key-file", self.pass_file, pin_disk)

        # Open before latching.
        self.assertIn("unseal:      open", self.run_tool("policy-status", disk).stdout.decode())
        self.run_tool("open", "--no-fallback", "--test", disk)
        self.run_tool("open", "--no-fallback", "--pin-file", pin_file, "--test", pin_disk)

        # Engage the one-way latch (and verify idempotency).
        self.run_tool("lock-unseal")
        self.run_tool("lock-unseal")
        self.assertIn("unseal:      latched locked until reboot",
                      self.run_tool("policy-status", disk).stdout.decode())

        # Subsequent policy unseals fail closed with exit 4 (cannot be unset).
        fail1 = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("latched locked until reboot", fail1.stderr.decode())
        fail2 = self.run_tool("open", "--no-fallback", "--pin-file", pin_file,
                              "--test", pin_disk, want=4)
        self.assertIn("latched locked until reboot", fail2.stderr.decode())

        # Passphrase open and reseal with --key-file still work once latched!
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
        self.run_tool("reseal", disk, want=3)
        self.run_tool("reseal", "--key-file", self.pass_file, disk)

        # PIN-protected reseal when latched still requires PIN and passphrase (--key-file).
        self.run_tool("reseal", "--key-file", self.pass_file, pin_disk, want=4)
        self.run_tool("reseal", "--pin-file", pin_file, pin_disk, want=3)
        res = self.run_tool("reseal", "--pin-file", pin_file,
                            "--key-file", self.pass_file, pin_disk)
        self.assertIn("pin=yes", res.stderr.decode())

        # Verify BOTH dracut and mkinitcpio hooks latch on:
        # (a) successful unlock, (b) passphrase fallback, (c) failing unlock, (d) no uuid.
        dracut = os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks-open.sh")
        mkinit = os.path.join(LUKS_DIR, "initrd/mkinitcpio/hooks/aurora-sep-luks")
        dev_dir = self.path("by-uuid")
        os.makedirs(dev_dir, exist_ok=True)
        fake_dev = os.path.join(dev_dir, "test-uuid")
        self.write("by-uuid/test-uuid", b"")

        for hook_path, is_mk in ((dracut, False), (mkinit, True)):
            base_script = self.read_bytes(hook_path).decode()
            base_script = base_script.replace("/dev/disk/by-uuid/", dev_dir + "/").replace(
                "/dev/mapper/", self.path("mapper") + "/").replace(
                '-b "$dev"', '-f "$dev"').replace("/run/aurora-sep-boot", self.path("run-boot"))
            base_script = base_script.replace("/boot", self.path("empty-boot"))
            for case, cmdline_txt, open_behavior, want_rc in (
                ("success", "aurora.sep.luks.uuid=test-uuid aurora.sep.luks.name=root\n",
                 "return 0", 0),
                ("fallback", "aurora.sep.luks.uuid=test-uuid aurora.sep.luks.name=root\n",
                 'if [ "$2" = "--no-fallback" ]; then return 4; fi; return 0', 0),
                ("fail_unlock", "aurora.sep.luks.uuid=test-uuid aurora.sep.luks.name=root\n",
                 "return 4", 1),
                ("no_uuid", "root=UUID=plain\n", "return 0", 0),
            ):
                with self.subTest(hook=os.path.basename(hook_path), case=case):
                    cf = self.write(f"cmdline-{is_mk}-{case}", cmdline_txt.encode())
                    script = base_script.replace("/proc/cmdline", cf)
                    if not is_mk and case in ("fallback", "fail_unlock"):
                        # Exercise dracut headless fallback path with systemd-ask-password.
                        script = script.replace("[ -c /dev/tty ]", "false")
                    prelude = f"""
modprobe() {{ :; }}
udevadm() {{ :; }}
blkid() {{ :; }}
systemd-ask-password() {{ echo "pw"; }}
aurora-sep-luks() {{
    echo "call:$*"
    case "$1" in
    open) {open_behavior} ;;
    lock-unseal) return 0 ;;
    esac
    return 0
}}
"""
                    run = subprocess.run(
                        ["bash", "-c", prelude + script + ("\nrun_hook" if is_mk else "")],
                        capture_output=True, timeout=15,
                    )
                    if want_rc == 0:
                        self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                    else:
                        self.assertNotEqual(run.returncode, 0, run.stdout.decode())
                    self.assertIn("call:lock-unseal", run.stdout.decode().splitlines())
        self.assertTrue(os.path.exists(fake_dev))

    def test_busy_live_root_allowed_for_policy_ops_and_open_test(self):
        for fmt in (self.format_ans, self.format_sw):
            with self.subTest(fmt=fmt.__name__):
                disk = self.new_disk("busy-" + fmt.__name__)
                fmt(disk)
                self.touch_mock("busy-disk")
                # Live mapped root (O_EXCL -> EBUSY) must allow all non-mapping policy ops and open --test.
                self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file, disk)
                self.run_tool("policy-status", disk)
                self.run_tool("open", "--no-fallback", "--test", disk)
                self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
                self.run_tool("reseal", disk)
                rk_out = self.run_tool("recovery-key", "--pbkdf2-iterations", "1000",
                                       "--key-file", self.pass_file, disk)
                rk_file = self.write("busy-rk-" + fmt.__name__, rk_out.stdout)
                self.run_tool("open", "--test", "--key-file", rk_file, disk)
                meta = self.dump_luks_json(disk)
                ver_ids = [int(k) for k, v in meta["tokens"].items()
                           if v.get("type") == "aurora-sep-verified"]
                self.run_tool("unenroll", "--token", str(ver_ids[0]), disk)
                # Exclusive mapping / formatting / migration MUST still refuse busy disks.
                busy_open = self.run_tool("open", "--key-file", self.pass_file,
                                          disk, "busyvol", want=1)
                self.assertIn("in use", busy_open.stderr.decode())
                busy_fmt = self.run_tool("format", "--experimental", "--yes", "--wipe",
                                         "--pbkdf2-iterations", "1000",
                                         "--key-file", self.pass_file, disk, want=1)
                self.assertIn("in use", busy_fmt.stderr.decode())
                self.remove_mock("busy-disk")

    def test_find_latest_policy_generation_prevents_pin_downgrade(self):
        disk = self.new_disk("gen.img")
        self.format_sw(disk)
        pin = self.write("gen_pin", b"135790\n")

        # Token 0 (gen 1, v1 boot, PIN-free)
        self.run_tool("enroll", "--banks", "kernel", "--key-file", self.pass_file, disk)
        orig_mbl = self.read_mbl()
        # Reboot to v2; enroll token 1 (gen 2, v2 boot, PIN-free)
        mbl_v2 = tamper_mbl_event(orig_mbl, 5)
        self.write_mbl(mbl_v2)
        self.run_tool("enroll", "--banks", "kernel", "--key-file", self.pass_file, disk)
        # Prune stale token 0 (e.g. via reseal --prune-stale or unenroll) so token slot 0 is free.
        self.run_tool("unenroll", "--token", "0", disk)
        # Enroll a newer PIN-protected token; CRYPT_ANY_TOKEN allocates lower token ID 0!
        self.run_tool("enroll", "--banks", "kernel", "--pin-file", pin,
                      "--key-file", self.pass_file, disk)

        meta = self.dump_luks_json(disk)
        ver = {int(k): v for k, v in meta["tokens"].items()
               if v.get("type") == "aurora-sep-verified"}
        pin_ids = [tid for tid, t in ver.items() if t["pin"]]
        nopin_ids = [tid for tid, t in ver.items() if not t["pin"]]
        self.assertEqual(len(pin_ids), 1)
        self.assertEqual(len(nopin_ids), 1)
        self.assertLess(pin_ids[0], nopin_ids[0], ver)
        self.assertGreater(ver[pin_ids[0]]["generation"], ver[nopin_ids[0]]["generation"])

        # reseal MUST inherit the newer lower-ID PIN token (not downgrade to higher-ID PIN-free)!
        self.run_tool("reseal", "--key-file", self.pass_file, disk, want=4)
        res = self.run_tool("reseal", "--pin-file", pin, disk)
        self.assertIn("pin=yes", res.stderr.decode())

        # Also test --prune-stale path end-to-end: v1 stale token 0 gets pruned, next PIN enroll
        # reuses freed lower ID 0 and reseal still preserves PIN.
        disk2 = self.new_disk("gen-prune.img")
        self.format_sw(disk2)
        self.write_mbl(orig_mbl)
        self.run_tool("enroll", "--banks", "kernel", "--key-file", self.pass_file, disk2)
        self.write_mbl(mbl_v2)
        self.run_tool("reseal", "--prune-stale", "--key-file", self.pass_file, disk2)
        self.run_tool("enroll", "--banks", "kernel", "--pin-file", pin,
                      "--key-file", self.pass_file, disk2)
        meta2 = self.dump_luks_json(disk2)
        ver2 = {int(k): v for k, v in meta2["tokens"].items()
                if v.get("type") == "aurora-sep-verified"}
        pin_id2 = [tid for tid, t in ver2.items() if t["pin"]][0]
        nopin_id2 = [tid for tid, t in ver2.items() if not t["pin"]][0]
        self.assertLess(pin_id2, nopin_id2, ver2)
        self.run_tool("reseal", "--key-file", self.pass_file, disk2, want=4)
        self.assertIn("pin=yes", self.run_tool("reseal", "--pin-file", pin, disk2).stderr.decode())

    def test_sw_unenroll_all_still_opens_with_passphrase(self):
        disk = self.new_disk("sw-unenroll.img")
        self.format_sw(disk)
        self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file, disk)
        self.run_tool("open", "--no-fallback", "--test", disk)

        self.run_tool("unenroll", "--all", disk)
        self.assertEqual(self.policies(disk), [])

        # Strict --no-fallback fails cleanly with exit 4.
        fail = self.run_tool("open", "--no-fallback", "--test", disk, want=4)
        self.assertIn("no SEP verified-boot policy tokens enrolled", fail.stderr.decode())

        # Key-file open and real mapping succeed!
        self.run_tool("open", "--test", "--key-file", self.pass_file, disk)
        self.run_tool("open", "--key-file", self.pass_file, disk, "swafter")
        self.assertTrue(os.path.exists(self.mock_path("map-swafter")))
        self.remove_mock("map-swafter")

        # Interactive TTY passphrase fallback succeeds (boot hook path after unenroll --all).
        pid, tty = self.at_a_terminal("open", "--test", disk)
        buf = b""
        while b"Passphrase: " not in buf:
            r, _, _ = select.select([tty], [], [], 10)
            self.assertTrue(r, buf)
            buf += os.read(tty, 4096)
        os.write(tty, b"correct horse battery staple\n")
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), 0, buf)

    def _run_without_ctty(self, args, prompt, answer, want=0):
        tty, theirs = pty.openpty()
        self.addCleanup(os.close, tty)
        run = subprocess.Popen(
            [TOOL, *args], stdin=theirs, stdout=theirs, stderr=theirs,
            start_new_session=True, env={**os.environ, "MOCK_DIR": self.mock},
        )
        os.close(theirs)
        said = b""
        deadline = os.times().elapsed + 15
        while prompt not in said:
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
        if prompt in said:
            self.assertFalse(termios.tcgetattr(tty)[3] & termios.ECHO)
            os.write(tty, answer)
            while select.select([tty], [], [], 10)[0]:
                try:
                    chunk = os.read(tty, 4096)
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                said += chunk
        self.assertEqual(run.wait(timeout=60), want, said)
        self.assertTrue(termios.tcgetattr(tty)[3] & termios.ECHO)
        return said

    def test_passphrase_and_pin_without_a_controlling_terminal(self):
        """mkinitcpio runs on /dev/console with no controlling terminal."""
        disk = self.new_disk("no-ctty-vb.img")
        self.format_sw(disk)
        pin = self.write("no_ctty_pin", b"246810\n")
        self.run_tool("enroll", "--banks", "kernel", "--pin-file", pin,
                      "--key-file", self.pass_file, disk)

        # 1. PIN-gated SEP verified-boot unlock without /dev/tty.
        said_pin = self._run_without_ctty(
            ["open", disk, "pinvol"], b"SEP Policy PIN: ", b"246810\n",
        )
        self.assertIn(b"SEP Policy PIN: ", said_pin)
        self.assertNotIn(b"246810", said_pin)
        self.assertNotIn(b"Passphrase: ", said_pin)
        self.assertTrue(os.path.exists(self.mock_path("map-pinvol")))
        self.remove_mock("map-pinvol")

        # 2. Boot measurement mismatch falls back to interactive passphrase without /dev/tty.
        orig_mbl = self.read_mbl()
        self.write_mbl(tamper_mbl_event(orig_mbl, 5))
        said_fb = self._run_without_ctty(
            ["open", disk, "fbvol"], b"Passphrase: ", b"correct horse battery staple\n",
        )
        self.assertIn(b"falling back to passphrase/recovery", said_fb)
        self.assertIn(b"Passphrase: ", said_fb)
        self.assertNotIn(b"battery staple", said_fb)
        self.assertTrue(os.path.exists(self.mock_path("map-fbvol")))
        self.remove_mock("map-fbvol")
        self.write_mbl(orig_mbl)

    def test_recovery_key_no_trailing_newline_when_redirected(self):
        disk = self.new_disk("rk-newline.img")
        self.format_sw(disk)

        # Non-tty redirection (like `recovery-key DEVICE > key.txt`) emits exact 71 bytes, no \n.
        rk_file = self.path("redirected.key")
        with open(rk_file, "wb") as out:
            run = subprocess.run(
                [TOOL, "recovery-key", "--pbkdf2-iterations", "1000",
                 "--key-file", self.pass_file, disk],
                stdout=out, stderr=subprocess.PIPE, timeout=60,
                env={**os.environ, "MOCK_DIR": self.mock},
            )
        self.assertEqual(run.returncode, 0, run.stderr.decode())
        raw = self.read_bytes(rk_file)
        self.assertEqual(len(raw), 71, raw)
        self.assertFalse(raw.endswith(b"\n"), raw)
        self.assertRegex(raw.decode(), r"^([0-9a-f]{8}-){7}[0-9a-f]{8}$")
        # Must open directly with --key-file without manual trimming!
        self.run_tool("open", "--test", "--key-file", rk_file, disk)

        # Same for `enroll --recovery-key` redirected to a file.
        rk_file2 = self.path("enroll-redirected.key")
        with open(rk_file2, "wb") as out:
            run2 = subprocess.run(
                [TOOL, "enroll", "--banks", "default", "--recovery-key",
                 "--pbkdf2-iterations", "1000", "--key-file", self.pass_file, disk],
                stdout=out, stderr=subprocess.PIPE, timeout=60,
                env={**os.environ, "MOCK_DIR": self.mock},
            )
        self.assertEqual(run2.returncode, 0, run2.stderr.decode())
        raw2 = self.read_bytes(rk_file2)
        self.assertEqual(len(raw2), 71, raw2)
        self.assertFalse(raw2.endswith(b"\n"), raw2)
        self.run_tool("open", "--test", "--key-file", rk_file2, disk)

        # On a TTY (isatty == 1), a trailing newline IS printed for interactive readability.
        pid, tty = self.at_a_terminal("recovery-key", "--pbkdf2-iterations", "1000",
                                      "--key-file", self.pass_file, disk)
        data = b""
        while True:
            r, _, _ = select.select([tty], [], [], 10)
            self.assertTrue(r, data)
            try:
                chunk = os.read(tty, 4096)
            except OSError as exc:
                if exc.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            data += chunk
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), 0, data)
        # PTY translates \n -> \r\n; first line must be the 71-byte key followed by newline.
        self.assertRegex(data.decode(), r"^([0-9a-f]{8}-){7}[0-9a-f]{8}\r?\n")

    def test_open_no_prompt_never_blocks_on_tty_for_pin(self):
        pin = self.write("noprompt_pin", b"246810\n")
        for fmt in (self.format_ans, self.format_sw):
            with self.subTest(fmt=fmt.__name__):
                disk = self.new_disk("noprompt-" + fmt.__name__)
                fmt(disk)
                self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file,
                              "--pin-file", pin, disk)

                # Even inside a real controlling PTY, --no-fallback --no-prompt must
                # fail closed immediately without printing "SEP Policy PIN: " or hanging.
                pid, tty = self.at_a_terminal("open", "--no-fallback", "--no-prompt",
                                              "--test", disk)
                data = b""
                while True:
                    r, _, _ = select.select([tty], [], [], 5)
                    self.assertTrue(r, data)
                    try:
                        chunk = os.read(tty, 4096)
                    except OSError as exc:
                        if exc.errno != errno.EIO:
                            raise
                        break
                    if not chunk:
                        break
                    data += chunk
                _, status = os.waitpid(pid, 0)
                self.assertEqual(os.waitstatus_to_exitcode(status), 4, data)
                text = data.decode()
                self.assertIn("SEP policy PIN required", text)
                self.assertNotIn("SEP Policy PIN: ", text)
                self.assertNotIn("Passphrase: ", text)

                # Supplying --pin-file with --no-fallback --no-prompt still unlocks cleanly.
                self.run_tool("open", "--no-fallback", "--no-prompt",
                              "--pin-file", pin, "--test", disk)

    def test_dracut_plymouth_pin_unlock_and_passphrase_fallback(self):
        dracut = os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks-open.sh")
        os.symlink(TOOL, self.path("aurora-sep-luks"))
        pin = self.write("ply_pin", b"246810\n")
        disk = self.new_disk("plymouth-sw.img")
        self.format_sw(disk)
        self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file,
                      "--pin-file", pin, disk)

        raw = self.read_bytes(dracut).decode()
        start = raw.index("unlock_volume() {")
        body = raw[start:raw.index("\n}", start) + 2]
        body = body.replace("/dev/disk/by-uuid/", "$mockroot/").replace(
            "/dev/mapper/", "$mockroot/mapper/").replace('-b "$dev"', '-f "$dev"')

        # Case 1: Plymouth active + user supplies the right SEP Policy PIN -> opens via PIN.
        script_ok = (
            'set -euo pipefail\n'
            'mockroot=$1; PATH=$mockroot:$PATH; allow_discards=""\n'
            'plymouth() { [ "${1:-}" = "--ping" ] && return 0; return 0; }\n'
            'systemd-ask-password() {\n'
            '    local nl="\\n" arg\n'
            '    echo "ask:$*" >>"$mockroot/prompts.log"\n'
            '    for arg in "$@"; do [ "$arg" = "-n" ] && nl=""; done\n'
            '    printf "246810%b" "$nl"\n'
            '}\n'
            + body + '\nunlock_volume "plymouth-sw.img" "plypin" "SEP Verified-Boot LUKS2"\n'
        )
        run_ok = subprocess.run(
            ["bash", "-c", script_ok, "hook", self.dir],
            capture_output=True, timeout=15,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run_ok.returncode, 0, run_ok.stdout.decode() + run_ok.stderr.decode())
        self.assertTrue(os.path.exists(self.mock_path("map-plypin")))
        self.remove_mock("map-plypin")
        prompts = self.read_bytes(self.path("prompts.log")).decode().splitlines()
        self.assertEqual(len(prompts), 1, prompts)
        self.assertIn("--timeout=0", prompts[0])
        self.assertIn("Enter SEP Policy PIN", prompts[0])

        # Case 2: 3 wrong PINs fall back to passphrase via systemd-ask-password -n.
        # Real systemd-ask-password appends a trailing newline unless -n is passed,
        # which would break --key-file - if -n were ever omitted.
        os.unlink(self.path("prompts.log"))
        script_fb = (
            'set -euo pipefail\n'
            'mockroot=$1; PATH=$mockroot:$PATH; allow_discards=""\n'
            'plymouth() { [ "${1:-}" = "--ping" ] && return 0; return 0; }\n'
            'systemd-ask-password() {\n'
            '    local nl="\\n" arg\n'
            '    echo "ask:$*" >>"$mockroot/prompts.log"\n'
            '    for arg in "$@"; do [ "$arg" = "-n" ] && nl=""; done\n'
            '    case "$*" in\n'
            '    *"SEP Policy PIN"*) printf "000000%b" "$nl" ;;\n'
            '    *) printf "correct horse battery staple%b" "$nl" ;;\n'
            '    esac\n'
            '}\n'
            + body + '\nunlock_volume "plymouth-sw.img" "plyfb" "SEP Verified-Boot LUKS2"\n'
        )
        run_fb = subprocess.run(
            ["bash", "-c", script_fb, "hook", self.dir],
            capture_output=True, timeout=15,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run_fb.returncode, 0, run_fb.stdout.decode() + run_fb.stderr.decode())
        self.assertTrue(os.path.exists(self.mock_path("map-plyfb")))
        self.remove_mock("map-plyfb")
        fb_prompts = self.read_bytes(self.path("prompts.log")).decode().splitlines()
        self.assertEqual(len(fb_prompts), 4, fb_prompts)
        self.assertTrue(all("--timeout=0" in p for p in fb_prompts), fb_prompts)
        self.assertTrue(all("SEP Policy PIN" in p for p in fb_prompts[:3]), fb_prompts)
        self.assertIn("passphrase or recovery key", fb_prompts[3])

    def test_pin_required_not_masked_by_later_stale_token(self):
        disk = self.new_disk("multi-token-pin.img")
        self.format_sw(disk)
        pin = self.write("mt_pin", b"246810\n")

        # Token 0 matches current boot and requires a PIN; token 1 predicts a
        # different kernel so it mismatches (-EKEYREJECTED) on current boot.
        self.run_tool("enroll", "--banks", "kernel", "--pin-file", pin,
                      "--key-file", self.pass_file, disk)
        next_digest = hashlib.sha384(b"future-kernel-image").hexdigest()
        self.run_tool("reseal", "--banks", "kernel", "--pin-file", pin,
                      "--predict-kernel", "sha384:" + next_digest, disk)

        # Without a PIN, token 0's -ENOANO must not be overwritten by token 1's
        # -EKEYREJECTED so Plymouth/systemd hooks still ask for the SEP PIN.
        fail = self.run_tool("open", "--no-fallback", "--no-prompt", "--test",
                             disk, want=4)
        self.assertIn("SEP policy PIN required", fail.stderr.decode())
        self.run_tool("open", "--no-fallback", "--no-prompt", "--pin-file", pin,
                      "--test", disk)

        # Once latched locked, -EKEYREVOKED still takes precedence.
        self.run_tool("lock-unseal")
        latched = self.run_tool("open", "--no-fallback", "--no-prompt", "--test",
                                disk, want=4)
        self.assertIn("latched locked until reboot", latched.stderr.decode())

    def test_plymouth_post_stage_and_mkinitcpio_unlock(self):
        dracut = os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks-open.sh")
        mkinit = os.path.join(LUKS_DIR, "initrd/mkinitcpio/hooks/aurora-sep-luks")
        os.symlink(TOOL, self.path("aurora-sep-luks"))
        pin = self.write("ply_stage_pin", b"246810\n")
        disk = self.new_disk("plymouth-stage.img")
        self.format_sw(disk)
        self.run_tool("enroll", "--banks", "default", "--key-file", self.pass_file,
                      "--pin-file", pin, disk)

        # 1. Dracut after execute_stage() hid splash:
        #    (a) With /dev/tty available, bypass Plymouth/systemd-ask-password and use TTY.
        raw_dr = self.read_bytes(dracut).decode()
        start = raw_dr.index("unlock_volume() {")
        body_dr = raw_dr[start:raw_dr.index("\n}", start) + 2]
        body_dr = body_dr.replace("/dev/disk/by-uuid/", "$mockroot/").replace(
            "/dev/mapper/", "$mockroot/mapper/").replace('-b "$dev"', '-f "$dev"')
        script_tty = (
            'set -euo pipefail\n'
            'mockroot=$1; PATH=$mockroot:$PATH; allow_discards=""; splash_hidden=yes\n'
            'plymouth() { echo "plymouth:$*" >>"$mockroot/dr-tty.log"; [ "${1:-}" = "--ping" ] && return 0; return 0; }\n'
            'systemd-ask-password() { echo "UNEXPECTED_SAP" >>"$mockroot/dr-tty.log"; return 1; }\n'
            + body_dr + '\nunlock_volume "plymouth-stage.img" "drtty" "SEP Verified-Boot LUKS2"\n'
        )
        self.answer_pin(*self.at_a_terminal("-c", script_tty, "hook", self.dir, program="/bin/bash"))
        self.assertTrue(os.path.exists(self.mock_path("map-drtty")))
        self.remove_mock("map-drtty")
        self.assertFalse(os.path.exists(self.path("dr-tty.log")))

        #    (b) Without /dev/tty (headless), restore splash before systemd-ask-password.
        body_headless = body_dr.replace("[ -c /dev/tty ]", "false")
        script_headless = (
            'set -euo pipefail\n'
            'mockroot=$1; PATH=$mockroot:$PATH; allow_discards=""; splash_hidden=yes\n'
            'plymouth() { echo "plymouth:$*" >>"$mockroot/dr-hl.log"; [ "${1:-}" = "--ping" ] && return 0; return 0; }\n'
            'systemd-ask-password() {\n'
            '    echo "sap:$*" >>"$mockroot/dr-hl.log"\n'
            '    printf "246810"\n'
            '}\n'
            + body_headless + '\nunlock_volume "plymouth-stage.img" "drhl" "SEP Verified-Boot LUKS2"\n'
        )
        run_hl = subprocess.run(
            ["bash", "-c", script_headless, "hook", self.dir],
            capture_output=True, timeout=15,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run_hl.returncode, 0, run_hl.stdout.decode() + run_hl.stderr.decode())
        self.assertTrue(os.path.exists(self.mock_path("map-drhl")))
        self.remove_mock("map-drhl")
        hl_log = self.read_bytes(self.path("dr-hl.log")).decode().splitlines()
        self.assertIn("plymouth:show-splash", hl_log)
        self.assertTrue(any(l.startswith("sap:") and "--timeout=0" in l for l in hl_log), hl_log)
        self.assertLess(
            hl_log.index("plymouth:show-splash"),
            next(i for i, l in enumerate(hl_log) if l.startswith("sap:")),
        )

        # 2. mkinitcpio Plymouth unlock via plymouth ask-for-password (PIN + passphrase fallback)
        #    and post-stage splash-hidden fallback.
        raw_mk = self.read_bytes(mkinit).decode()
        mk_start = raw_mk.index("_aurora_splash_hidden=")
        mk_end = raw_mk.index("\n_aurora_lock_unseal()", mk_start)
        body_mk = raw_mk[mk_start:mk_end]
        body_mk = body_mk.replace("/dev/disk/by-uuid/", "$mockroot/").replace(
            "/dev/mapper/", "$mockroot/mapper/").replace('-b "$dev"', '-f "$dev"')

        # Empty PATH bin dir with only aurora-sep-luks so systemd-ask-password is absent.
        mk_bin = self.path("mk-bin")
        os.makedirs(mk_bin, exist_ok=True)
        os.symlink(TOOL, os.path.join(mk_bin, "aurora-sep-luks"))

        # (a) PIN unlock via plymouth ask-for-password (includes trailing newline to verify strip).
        script_mk_pin = (
            'mockroot=$1; PATH="$mockroot/mk-bin"\n'
            'plymouth() {\n'
            '    echo "plymouth:$*" >>"$mockroot/mk-pin.log"\n'
            '    case "$1" in\n'
            '    --ping) return 0 ;;\n'
            '    ask-for-password) printf "246810\\n"; return 0 ;;\n'
            '    esac\n'
            '    return 0\n'
            '}\n'
            + body_mk + '\n_aurora_sep_unlock "plymouth-stage.img" "mkpin" "" "SEP Verified-Boot LUKS2"\n'
        )
        run_mk_pin = subprocess.run(
            ["/bin/sh", "-c", script_mk_pin, "hook", self.dir],
            capture_output=True, timeout=15,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run_mk_pin.returncode, 0,
                         run_mk_pin.stdout.decode() + run_mk_pin.stderr.decode())
        self.assertTrue(os.path.exists(self.mock_path("map-mkpin")))
        self.remove_mock("map-mkpin")
        mk_pin_log = self.read_bytes(self.path("mk-pin.log")).decode().splitlines()
        self.assertTrue(any("ask-for-password" in l and "SEP Policy PIN" in l for l in mk_pin_log),
                        mk_pin_log)

        # (b) 3 wrong PINs fall back to passphrase via plymouth ask-for-password.
        script_mk_fb = (
            'mockroot=$1; PATH="$mockroot/mk-bin"\n'
            'plymouth() {\n'
            '    echo "plymouth:$*" >>"$mockroot/mk-fb.log"\n'
            '    case "$1" in\n'
            '    --ping) return 0 ;;\n'
            '    ask-for-password)\n'
            '        case "$*" in\n'
            '        *"SEP Policy PIN"*) printf "000000\\n" ;;\n'
            '        *) printf "correct horse battery staple\\n" ;;\n'
            '        esac\n'
            '        return 0\n'
            '        ;;\n'
            '    esac\n'
            '    return 0\n'
            '}\n'
            + body_mk + '\n_aurora_sep_unlock "plymouth-stage.img" "mkfb" "" "SEP Verified-Boot LUKS2"\n'
        )
        run_mk_fb = subprocess.run(
            ["/bin/sh", "-c", script_mk_fb, "hook", self.dir],
            capture_output=True, timeout=15,
            env={**os.environ, "MOCK_DIR": self.mock},
        )
        self.assertEqual(run_mk_fb.returncode, 0,
                         run_mk_fb.stdout.decode() + run_mk_fb.stderr.decode())
        self.assertTrue(os.path.exists(self.mock_path("map-mkfb")))
        self.remove_mock("map-mkfb")
        mk_fb_asks = [l for l in self.read_bytes(self.path("mk-fb.log")).decode().splitlines()
                      if "ask-for-password" in l]
        self.assertEqual(len(mk_fb_asks), 4, mk_fb_asks)
        self.assertTrue(all("SEP Policy PIN" in l for l in mk_fb_asks[:3]), mk_fb_asks)
        self.assertIn("passphrase or recovery key", mk_fb_asks[3])

        # (c) Post-stage _aurora_splash_hidden=yes skips Plymouth and prompts on console.
        script_mk_hidden = (
            'mockroot=$1; PATH="$mockroot/mk-bin"\n'
            'plymouth() { echo "UNEXPECTED_PLY:$*" >>"$mockroot/mk-hid.log"; return 0; }\n'
            + body_mk + '\n_aurora_splash_hidden=yes\n'
            '_aurora_sep_unlock "plymouth-stage.img" "mkhid" "" "SEP Verified-Boot LUKS2"\n'
        )
        self.answer_pin(*self.at_a_terminal("-c", script_mk_hidden, "hook", self.dir, program="/bin/sh"))
        self.assertTrue(os.path.exists(self.mock_path("map-mkhid")))
        self.remove_mock("map-mkhid")
        self.assertFalse(os.path.exists(self.path("mk-hid.log")))

    def test_initrd_builders_keystore_and_omit_drivers(self):
        destdir = self.path("staged-install")
        inst = subprocess.run(
            ["make", "-C", LUKS_DIR, f"DESTDIR={destdir}", "install-initrd"],
            capture_output=True, timeout=60,
        )
        self.assertEqual(inst.returncode, 0, inst.stdout.decode() + inst.stderr.decode())
        dracut_mod = os.path.join(
            destdir, "usr/lib/dracut/modules.d/90aurora-sep-luks/module-setup.sh")
        mk_install = os.path.join(destdir, "usr/lib/initcpio/install/aurora-sep-luks")
        initrd_dir = os.path.join(destdir, "usr/lib/aurora-sep-luks")

        sysroot = self.path("sysroot")
        os.makedirs(os.path.join(sysroot, "var/lib"), exist_ok=True)
        self.write("sysroot/var/lib/aurora-sep-keybag.bin", b"keybag-bytes")
        self.write("sysroot/var/lib/aurora-sep-refkey.bin", b"refkey-bytes")

        # Test dracut module-setup.sh with and without keystore_only support.
        for has_ks in (True, False):
            with self.subTest(builder="dracut", keystore_only=has_ks):
                initdir = self.path(f"dracut-initdir-{has_ks}")
                os.makedirs(initdir, exist_ok=True)
                log_file = self.path(f"dracut-log-{has_ks}")
                parms = "keystore_only:load keystore only (int)" if has_ks else "debug:enable debug"
                harness = f"""
set -euo pipefail
kernel="6.19-test"
moddir="{os.path.dirname(dracut_mod)}"
initdir="{initdir}"
dracutsysrootdir="{sysroot}"
systemdsystemunitdir="/usr/lib/systemd/system"
omit_drivers="apple_sep"
hostonly=1
modinfo() {{ printf '%s\\n' "{parms}"; }}
instmods() {{ echo "instmods omit=${{omit_drivers}} hostonly=${{hostonly}} $*" >>"{log_file}"; }}
inst_multiple() {{ echo "inst_multiple $*" >>"{log_file}"; }}
inst_script() {{ mkdir -p "$initdir/$(dirname "$2")"; cp "$1" "$initdir/$2"; echo "inst_script $2" >>"{log_file}"; }}
inst_simple() {{
    local src="$1" dst="${{2:-$1}}"
    [[ -e "$src" ]] || src="$dracutsysrootdir$src"
    mkdir -p "$initdir/$(dirname "$dst")"
    cp "$src" "$initdir/$dst"
    echo "inst_simple $dst" >>"{log_file}"
}}
ln_r() {{ echo "ln_r $1 -> $2" >>"{log_file}"; }}
dwarning() {{ echo "dwarning $*" >>"{log_file}"; }}
source "{dracut_mod}"
echo "depends=$(depends)" >>"{log_file}"
installkernel
install
"""
                run = subprocess.run(["bash", "-c", harness], capture_output=True, timeout=15)
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                log = self.read_bytes(log_file).decode()
                self.assertIn("depends=dm crypt systemd", log)
                self.assertTrue(os.path.exists(
                    os.path.join(initdir, "usr/lib/udev/rules.d/64-aurora-sep-store.rules")))
                if has_ks:
                    self.assertIn("instmods omit= hostonly= apple_sep apple-sep-ans apple_sep_ans", log)
                    kb = os.path.join(initdir, "var/lib/aurora-sep-keybag.bin")
                    rk = os.path.join(initdir, "var/lib/aurora-sep-refkey.bin")
                    self.assertTrue(os.path.exists(kb))
                    self.assertTrue(os.path.exists(rk))
                    self.assertEqual(os.stat(kb).st_mode & 0o777, 0o600)
                    self.assertEqual(os.stat(rk).st_mode & 0o777, 0o600)
                    sums = self.read_bytes(
                        os.path.join(initdir, "usr/lib/aurora-sep/initrd-keystore.sha256")).decode()
                    self.assertIn("/var/lib/aurora-sep-keybag.bin", sums)
                    self.assertIn("/var/lib/aurora-sep-refkey.bin", sums)
                    self.assertIn("blacklist apple_sep", self.read_bytes(
                        os.path.join(initdir, "etc/modprobe.d/aurora-sep-luks.conf")).decode())
                else:
                    inst_mods = [m for l in log.splitlines() if l.startswith("instmods ")
                                 for m in l.split()[3:]]
                    self.assertNotIn("apple_sep", inst_mods)
                    self.assertNotIn("apple_sep_ans", inst_mods)
                    self.assertNotIn("apple-sep-ans", inst_mods)
                    self.assertIn("dwarning", log)
                    self.assertFalse(os.path.exists(
                        os.path.join(initdir, "var/lib/aurora-sep-keybag.bin")))

        # Test mkinitcpio install hook with and without keystore_only support.
        for has_ks in (True, False):
            with self.subTest(builder="mkinitcpio", keystore_only=has_ks):
                buildroot = self.path(f"mk-buildroot-{has_ks}")
                os.makedirs(buildroot, exist_ok=True)
                log_file = self.path(f"mk-log-{has_ks}")
                parms = "keystore_only:load keystore only (int)" if has_ks else "debug:enable debug"
                harness = f"""
set -euo pipefail
KERNELVERSION="6.19-test"
BUILDROOT="{buildroot}"
AURORA_SEP_LUKS_INITRD_DIR="{initrd_dir}"
AURORA_SEP_SYSROOT="{sysroot}"
modinfo() {{ printf '%s\\n' "{parms}"; }}
add_module() {{ echo "add_module $*" >>"{log_file}"; }}
add_binary() {{ echo "add_binary $*" >>"{log_file}"; }}
add_file() {{
    local src="$1" dst="${{2:-$1}}" mode="${{3:-}}"
    mkdir -p "$BUILDROOT/$(dirname "$dst")"
    cp "$src" "$BUILDROOT/$dst"
    [[ -n $mode ]] && chmod "$mode" "$BUILDROOT/$dst"
    echo "add_file $dst $mode" >>"{log_file}"
}}
add_runscript() {{ echo "add_runscript" >>"{log_file}"; }}
warning() {{ echo "warning $*" >>"{log_file}"; }}
source "{mk_install}"
build
"""
                run = subprocess.run(["bash", "-c", harness], capture_output=True, timeout=15)
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                log = self.read_bytes(log_file).decode()
                self.assertIn("add_binary udevadm", log)
                self.assertIn("add_binary modinfo", log)
                self.assertIn("add_file /usr/lib/udev/rules.d/64-aurora-sep-store.rules", log)
                if has_ks:
                    self.assertIn("add_module apple_sep", log)
                    self.assertIn("add_module apple_sep_ans?", log)
                    self.assertIn("add_file /var/lib/aurora-sep-keybag.bin 0600", log)
                    self.assertIn("add_file /var/lib/aurora-sep-refkey.bin 0600", log)
                    self.assertTrue(os.path.exists(
                        os.path.join(buildroot, "usr/lib/aurora-sep/initrd-keystore.sha256")))
                    self.assertIn("blacklist apple_sep", self.read_bytes(
                        os.path.join(buildroot, "etc/modprobe.d/aurora-sep-luks.conf")).decode())
                else:
                    self.assertNotIn("add_module apple_sep", log)
                    self.assertIn("warning", log)

    def test_initrd_runtime_sep_loading_safety(self):
        dracut = os.path.join(LUKS_DIR, "initrd/dracut/90aurora-sep-luks/aurora-sep-luks-open.sh")
        mkinit = os.path.join(LUKS_DIR, "initrd/mkinitcpio/hooks/aurora-sep-luks")
        dev_dir = self.path("rt-by-uuid")
        os.makedirs(dev_dir, exist_ok=True)
        self.write("rt-by-uuid/enc-uuid", b"")

        for hook_path, is_mk in ((dracut, False), (mkinit, True)):
            base = self.read_bytes(hook_path).decode()
            base = base.replace("/dev/disk/by-uuid/", dev_dir + "/").replace(
                "/dev/mapper/", self.path("rt-mapper") + "/").replace(
                '-b "$dev"', '-f "$dev"').replace(
                "/run/aurora-sep-boot", self.path("rt-run-boot")).replace(
                "/boot", self.path("rt-empty-boot")).replace(
                "/sys/module/apple_sep", self.path("rt-sys-sep")).replace(
                "/usr/lib/aurora-sep", self.path("rt-usr-sep")).replace(
                "/run/aurora-sep", self.path("rt-run-sep"))

            # 1. Plain unencrypted boot must NEVER modprobe apple_sep or apple_sep_ans.
            with self.subTest(hook=os.path.basename(hook_path), case="plain_no_sep_load"):
                cf = self.write(f"rt-cmd-plain-{is_mk}", b"root=UUID=plain\n")
                script = base.replace("/proc/cmdline", cf)
                prelude = """
modinfo() { echo "keystore_only:load keystore only"; }
modprobe() { echo "modprobe:$*"; }
udevadm() { echo "udevadm:$*"; }
blkid() { :; }
aurora-sep-luks() { echo "luks:$*"; return 0; }
"""
                run = subprocess.run(
                    ["bash", "-c", prelude + script + ("\nrun_hook" if is_mk else "")],
                    capture_output=True, timeout=15,
                )
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                out = run.stdout.decode()
                self.assertNotIn("modprobe:-q apple_sep", out)

            # 2. Encrypted boot with keystore_only waits for store, loads keystore_only=1,
            #    publishes initrd-keystore.sha256, and only then loads apple_sep_ans.
            with self.subTest(hook=os.path.basename(hook_path), case="encrypted_keystore_only"):
                sys_sep = self.path("rt-sys-sep")
                if os.path.exists(sys_sep):
                    os.unlink(sys_sep)
                usr_sep = self.path("rt-usr-sep")
                run_sep = self.path("rt-run-sep")
                os.makedirs(usr_sep, exist_ok=True)
                self.write("rt-usr-sep/initrd-keystore.sha256",
                           b"deadbeef  /var/lib/aurora-sep-keybag.bin\n")
                if os.path.exists(os.path.join(run_sep, "initrd-keystore.sha256")):
                    os.unlink(os.path.join(run_sep, "initrd-keystore.sha256"))
                cf = self.write(f"rt-cmd-enc-{is_mk}",
                                b"aurora.sep.ans.uuid=enc-uuid aurora.sep.ans.name=root\n")
                script = base.replace("/proc/cmdline", cf)
                prelude = f"""
modinfo() {{ echo "keystore_only:load keystore only"; }}
modprobe() {{
    echo "modprobe:$*"
    if [ "$2" = "apple_sep" ] && [ "${{3:-}}" = "keystore_only=1" ]; then
        : > "{sys_sep}"
    fi
}}
udevadm() {{ echo "udevadm:$*"; }}
blkid() {{ :; }}
aurora-sep-luks() {{ echo "luks:$*"; return 0; }}
"""
                run = subprocess.run(
                    ["bash", "-c", prelude + script + ("\nrun_hook" if is_mk else "")],
                    capture_output=True, timeout=15,
                )
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                lines = run.stdout.decode().splitlines()
                self.assertIn("udevadm:wait --timeout=10 /dev/disk/by-id/aurora-sep-store", lines)
                self.assertIn("modprobe:-q apple_sep keystore_only=1", lines)
                self.assertIn("modprobe:-q apple_sep_ans", lines)
                self.assertLess(
                    lines.index("udevadm:wait --timeout=10 /dev/disk/by-id/aurora-sep-store"),
                    lines.index("modprobe:-q apple_sep keystore_only=1"),
                )
                self.assertLess(
                    lines.index("modprobe:-q apple_sep keystore_only=1"),
                    lines.index("modprobe:-q apple_sep_ans"),
                )
                self.assertIn("deadbeef", self.read_bytes(
                    os.path.join(run_sep, "initrd-keystore.sha256")).decode())
                if os.path.exists(sys_sep):
                    os.unlink(sys_sep)

            # 3. Encrypted boot when kernel lacks keystore_only skips both apple_sep and apple_sep_ans.
            with self.subTest(hook=os.path.basename(hook_path), case="no_keystore_only_param"):
                cf = self.write(f"rt-cmd-oldk-{is_mk}",
                                b"aurora.sep.luks.uuid=enc-uuid aurora.sep.luks.name=root\n")
                script = base.replace("/proc/cmdline", cf)
                prelude = """
modinfo() { echo "debug:enable debug"; }
modprobe() { echo "modprobe:$*"; }
udevadm() { echo "udevadm:$*"; }
blkid() { :; }
aurora-sep-luks() { echo "luks:$*"; return 0; }
"""
                run = subprocess.run(
                    ["bash", "-c", prelude + script + ("\nrun_hook" if is_mk else "")],
                    capture_output=True, timeout=15,
                )
                self.assertEqual(run.returncode, 0, run.stdout.decode() + run.stderr.decode())
                out = run.stdout.decode()
                self.assertNotIn("modprobe:-q apple_sep", out)
                self.assertIn("modprobe:-q dm_crypt", out)


if __name__ == "__main__":
    unittest.main()
