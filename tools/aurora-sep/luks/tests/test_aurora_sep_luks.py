# SPDX-License-Identifier: GPL-2.0-only
"""aurora-sep-luks against a pretend kernel (mock-kernel.c). Run with `make check`."""

import base64
import errno
import hashlib
import json
import os
import pty
import re
import resource
import select
import shutil
import struct
import subprocess
import tempfile
import termios
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "aurora-sep-luks-mock")
PBKDF = ["--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000"]
MIB = 1 << 20
DATA_AT = 16 * MIB

APPLE_TYPES = ["7c3457ef-0000-11aa-aa11-00306543ecac",  # APFS
               "69646961-6700-11aa-aa11-00306543ecac",  # iBoot system container
               "52637672-7900-11aa-aa11-00306543ecac"]  # recoveryOS

MAP = struct.Struct("<129s3xIIIIIQQ32s")


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="aurora-sep-luks-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.mock = os.path.join(self.dir, "mock")
        os.mkdir(self.mock)
        self.disk = self.new_disk("disk")
        self.write("pass", b"correct horse")

    def new_disk(self, name, size=64 * MIB):
        with open(self.path(name), "wb") as f:
            f.truncate(size)
        return self.path(name)

    def path(self, name):
        return os.path.join(self.dir, name)

    def write(self, name, data):
        with open(self.path(name), "wb") as f:
            f.write(data)
        return self.path(name)

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def run_tool(self, *args, want=0, stdin=b"", **options):
        run = subprocess.run([TOOL, *args], input=stdin, capture_output=True, timeout=60,
                             env={**os.environ, "MOCK_DIR": self.mock}, **options)
        self.assertEqual(run.returncode, want, (args, run.stdout, run.stderr))
        return (run.stdout + run.stderr).decode()

    def format(self, *args, disk=None, want=0, key="pass", **options):
        return self.run_tool("format", "--experimental", "--yes", "--pbkdf2-iterations", "1000",
                             "--key-file", self.path(key), *args, disk or self.disk, want=want,
                             **options)

    def refuses_format(self, says, *args, calls=("info",), **options):
        """Not a byte of the disk changes, and the enclave makes no key."""
        before = self.read("disk")
        self.forget_calls()
        self.assertIn(says, self.format(*args, **{"want": 1, **options}))
        self.assertEqual(self.read("disk"), before)
        self.assertEqual(self.calls(), list(calls))

    def open(self, name="vol", *args, disk=None, want=0, key="pass"):
        return self.run_tool("open", "--key-file", self.path(key), *args, disk or self.disk, name,
                             want=want)

    def inject(self, op, error, count=1, skip=0):
        with open(os.path.join(self.mock, "fail-" + op), "w") as f:
            f.write(f"{error} {count} {skip}\n")

    def pretend(self, name, content=""):
        with open(os.path.join(self.mock, name), "w") as f:
            f.write(content)

    def lines(self, name):
        try:
            with open(os.path.join(self.mock, name)) as f:
                return f.read().split()
        except FileNotFoundError:
            return []

    def calls(self):
        return self.lines("calls")

    def answers(self):
        return self.lines("answers")

    def forget_calls(self):
        for name in ("calls", "answers"):
            if self.lines(name):
                os.unlink(os.path.join(self.mock, name))

    def maps(self):
        return sorted(n[4:] for n in os.listdir(self.mock) if n.startswith("map-"))

    def map(self, name="vol"):
        with open(os.path.join(self.mock, "map-" + name), "rb") as f:
            v = MAP.unpack(f.read())
        return dict(uuid=v[0].split(b"\0")[0].decode(), loaded=v[2], live=v[3], flags=v[5],
                    start=v[6], sectors=v[7], key=v[8])

    def cryptsetup(self, *args, want=0):
        run = subprocess.run(["cryptsetup", *args], capture_output=True, stdin=subprocess.DEVNULL,
                             timeout=60)
        self.assertEqual(run.returncode, want, (args, run.stdout, run.stderr))
        return run.stdout.decode()

    def header(self, at=0, disk=None):
        with open(disk or self.disk, "rb") as f:
            f.seek(at)
            binary = f.read(4096)
            size = struct.unpack(">Q", binary[8:16])[0]
            area = f.read(size - 4096)
        return binary, area

    def metadata(self, disk=None):
        return json.loads(self.header(disk=disk)[1].rstrip(b"\0"))

    def edit_metadata(self, change):
        """Change the JSON of both header copies and sign it, as a damaged or foreign tool might."""
        size = len(b"".join(self.header()))
        for at in (0, size):
            binary, area = self.header(at)
            data = json.loads(area.rstrip(b"\0"))
            change(data)
            area = json.dumps(data, separators=(",", ":")).encode().ljust(len(area), b"\0")
            binary = binary[:448] + bytes(64) + binary[512:]
            digest = hashlib.sha256(binary + area).digest().ljust(64, b"\0")
            with open(self.disk, "r+b") as f:
                f.seek(at)
                f.write(binary[:448] + digest + binary[512:] + area)

    def token(self):
        tokens = [t for t in self.metadata()["tokens"].values() if t["type"] == "aurora-sep-ans"]
        self.assertEqual(len(tokens), 1)
        return tokens[0]


class Format(Case):
    def test_header(self):
        out = self.format()
        self.assertIn("new volume", out)
        data = self.metadata()
        self.assertEqual(data["segments"], {"0": {
            "type": "crypt", "offset": str(DATA_AT), "size": "dynamic", "iv_tweak": "0",
            "encryption": "aurora_sep_ans-xts-plain64", "sector_size": 4096}})
        self.assertNotIn("requirements", data["config"])
        self.assertEqual(data["keyslots"]["0"]["key_size"], 32)
        self.assertEqual(data["keyslots"]["0"]["area"]["key_size"], 64)
        token = self.token()
        self.assertEqual((token["keyslots"], token["version"]), ([], 1))
        record = base64.b64decode(token["key"], validate=True)
        self.assertEqual(record[:8], b"AURSEANS")
        self.assertEqual(self.metadata(), json.loads(self.header(16384)[1].rstrip(b"\0")))
        # Opened from the disk once more after it was written.
        self.assertEqual(self.calls(), ["info", "create", "verify"])

    def test_secret_is_nowhere_in_the_clear(self):
        self.format()
        self.cryptsetup("luksDump", "-q", "--dump-volume-key", "--volume-key-file",
                        self.path("secret"), "--key-file", self.path("pass"), self.disk)
        secret = self.read("secret")
        self.assertEqual(len(secret), 32)
        data = self.read("disk")
        self.assertNotIn(secret, data)
        self.assertNotIn(secret[:8], data)
        self.assertNotIn(base64.b64encode(secret), data)

    def test_every_volume_has_its_own_secret_and_record(self):
        other = self.new_disk("other")
        self.format()
        self.format(disk=other)
        first, second = self.metadata(), self.metadata(other)
        self.assertNotEqual(first["digests"], second["digests"])
        self.assertNotEqual([t["key"] for t in first["tokens"].values()],
                            [t["key"] for t in second["tokens"].values()])

    def test_failures_leave_the_disk_alone(self):
        for op, error, status in [("info", errno.ENODEV, 1), ("create", errno.EPERM, 1),
                                  ("create", errno.EROFS, 1), ("create", errno.ENOSPC, 1),
                                  ("create", errno.ECANCELED, 1),
                                  ("create", errno.EKEYREJECTED, 4)]:
            with self.subTest(op=op, error=error):
                self.inject(op, error)
                out = self.format(want=status)
                self.assertEqual("Experimental:" in out, op == "create")
                self.assertEqual(self.read("disk").count(0), 64 * MIB)

    def test_says_when_the_enclave_is_full(self):
        self.inject("create", errno.ENOSPC)
        self.refuses_format("nearly full", calls=["info", "create"])

    def test_says_who_refused_a_new_key(self):
        """xart_guard's refusal is the kernel's, and a new key is from no other Mac."""
        file = self.path("probe")
        for error, status, says in [(errno.ECANCELED, 1, "xart_guard, not the Secure Enclave"),
                                    (errno.EPERM, 1, "needs root, and xart_guard must not block writes"),
                                    (errno.EKEYREJECTED, 4, "the Secure Enclave refused")]:
            for args in (["format", "--experimental", "--yes", "--key-file", self.path("pass"),
                          self.disk], ["probe", "create", file]):
                with self.subTest(error=error, args=args):
                    self.forget_calls()
                    self.inject("create", error)
                    out = self.run_tool(*args, want=status)
                    self.assertIn(says, out)
                    self.assertNotIn("another Mac", out)
                    self.assertEqual(self.calls(), ["info", "create"])
                    self.assertFalse(os.path.exists(file))

    def test_needs_experimental(self):
        out = self.run_tool("format", "--yes", "--key-file", self.path("pass"), self.disk, want=2)
        self.assertIn("--experimental", out)
        self.assertEqual(self.calls(), [])
        self.assertEqual(self.read("disk").count(0), 64 * MIB)

    def test_no_key_without_a_header(self):
        """The enclave cannot take a key back, so it is asked when the rest is done."""
        def no_large_files():
            resource.setrlimit(resource.RLIMIT_FSIZE, (32 * MIB, 32 * MIB))
        # Python ignores SIGXFSZ, and so does the tool then: it gets EFBIG.
        self.refuses_format("cannot make a LUKS2 header", preexec_fn=no_large_files,
                            restore_signals=False)
        self.format()

    def test_longest_record_fits(self):
        """What the rehearsal puts in the header leaves nothing behind."""
        self.format()
        self.assertEqual(list(self.metadata()["tokens"]), ["0"])
        self.assertEqual(len(base64.b64decode(self.token()["key"])), 32 + 300 + 346 + 32)

    def test_disk_replaced_meanwhile(self):
        """The disk that was checked is the one that is written and read back."""
        fifo = self.path("fifo")
        os.mkfifo(fifo)
        run = subprocess.Popen([TOOL, "format", "--experimental", "--yes", "--pbkdf2-iterations",
                                "1000", "--key-file", fifo, self.disk], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, env={**os.environ, "MOCK_DIR": self.mock})
        with open(fifo, "wb") as f:  # waits until the tool asks for the passphrase
            os.rename(self.disk, self.path("moved"))
            self.new_disk("disk")
            f.write(b"correct horse")
        out = run.communicate(timeout=60)[0]
        self.assertEqual(run.returncode, 0, out)
        self.assertEqual(self.read("disk").count(0), 64 * MIB)
        self.open(disk=self.path("moved"))

    def test_failed_check_is_an_error(self):
        self.inject("verify", errno.EKEYREJECTED)
        self.assertIn("does not open", self.format(want=4))

    def test_waits_for_the_enclave(self):
        self.inject("create", errno.EAGAIN, 2)
        self.assertIn("Waiting", self.format())
        self.assertEqual(self.calls().count("create"), 3)

    def test_other_disks(self):
        self.pretend("plain-disk")
        self.refuses_format("does not take", calls=[])

    def test_small_disk(self):
        self.assertIn("too small", self.format(disk=self.new_disk("small", 20 * MIB), want=1))

    def test_other_data_needs_wipe(self):
        subprocess.run(["mkfs.ext4", "-q", self.disk], check=True)
        before = self.read("disk")
        self.assertIn("holds ext4", self.format(want=1))
        self.assertEqual(self.read("disk"), before)
        self.format("--wipe")
        self.open()

    def test_again_needs_wipe(self):
        self.format()
        self.assertIn("holds crypto_LUKS", self.format(want=1))
        self.open()
        old = self.map()["key"]
        self.run_tool("close", "vol")
        self.format("--wipe")
        self.open()
        self.assertNotEqual(self.map()["key"], old)

    def test_only_partitions(self):
        """A whole disk is refused whatever it holds, even nothing anyone knows."""
        self.pretend("whole-disk")
        self.refuses_format("not a partition", calls=[])
        with open(self.disk, "r+b") as f:
            f.write(os.urandom(MIB))
        self.refuses_format("not a partition", calls=[])
        self.refuses_format("not a partition", "--wipe", calls=[])

    def test_partition_type_must_be_known(self):
        self.pretend("part-type")
        self.refuses_format("cannot read its partition type", calls=[])
        self.refuses_format("cannot read its partition type", "--wipe", calls=[])

    def test_apple_partitions_are_never_overwritten(self):
        for part_type in APPLE_TYPES:
            with self.subTest(part_type=part_type):
                self.pretend("part-type", part_type)
                self.refuses_format("Apple partition", calls=[])
                self.refuses_format("Apple partition", "--wipe", calls=[])

    def test_apfs_is_never_overwritten(self):
        # nx_superblock_t: checksum, oid 1, xid, type; then NXSB and the block size.
        block = bytearray(4096)
        struct.pack_into("<QQI", block, 8, 1, 1, 0x80000001)
        struct.pack_into("<4sI", block, 32, b"NXSB", 4096)
        words = struct.unpack("<1022I", block[8:])
        low = high = 0
        for word in words:
            low = (low + word) % 0xffffffff
            high = (high + low) % 0xffffffff
        check = 0xffffffff - (low + high) % 0xffffffff
        struct.pack_into("<II", block, 0, check, 0xffffffff - (low + check) % 0xffffffff)
        def blkid():
            return subprocess.run(["blkid", "-p", "-o", "value", "-s", "TYPE", self.disk],
                                  capture_output=True).stdout
        # With the right checksum, with a wrong one, and when only the magic is left.
        # Whether blkid knows it by a wrong one depends on its version.
        for change, known in [(None, b"apfs\n"), (0, None), (100, None), (None, b"")]:
            if change is not None:
                block[change] ^= 1
            elif not known:
                block[:32], block[36:] = bytes(32), bytes(4096 - 36)
            with open(self.disk, "r+b") as f:
                f.write(block)
            with self.subTest(change=change, known=known):
                if known is not None:
                    self.assertEqual(blkid(), known)
                self.refuses_format("holds APFS", calls=[])
                self.refuses_format("holds APFS", "--wipe", calls=[])

    def test_partitioned_disk_is_never_overwritten(self):
        subprocess.run(["sfdisk", "-q", self.disk], input=b"label: gpt\n,\n", check=True)
        self.refuses_format("partition table", "--wipe", calls=[])

    def test_confirmation(self):
        args = ["format", "--experimental", "--key-file", self.path("pass"), "--pbkdf2-iterations",
                "1000", self.disk]
        out = self.run_tool(*args, want=1, stdin=b"yes\n")
        self.assertIn("nothing changed", out)
        # Whoever is asked has been told.
        self.assertLess(out.index("Experimental:"), out.index("Type YES"))
        self.assertLess(out.index("only this Mac can open it"), out.index("Type YES"))
        self.assertEqual(self.calls(), ["info"])
        self.run_tool(*args, stdin=b"YES\n")

    def test_empty_passphrase(self):
        self.write("empty", b"")
        self.format(key="empty", want=1)
        self.assertNotIn("create", self.calls())


class Open(Case):
    def setUp(self):
        super().setUp()
        self.format()
        self.forget_calls()

    def test_open_and_close(self):
        self.open()
        self.assertEqual(self.calls(), ["info", "load", "resume"])
        made = self.map()
        self.assertEqual((made["loaded"], made["live"], made["flags"]), (1, 1, 0))
        self.assertEqual(made["start"], DATA_AT // 512)
        self.assertEqual(made["sectors"], 48 * MIB // 512)
        uuid = self.cryptsetup("luksUUID", self.disk).strip()
        self.assertEqual(made["uuid"], "AURORA-SEP-ANS-" + uuid)
        self.assertIn("active", self.run_tool("status", "vol"))
        self.run_tool("close", "vol")
        self.assertEqual(self.maps(), [])
        self.run_tool("status", "vol", want=1)

    def test_other_disks(self):
        self.pretend("plain-disk")
        self.assertIn("does not take", self.open(want=1))
        self.assertEqual((self.maps(), self.calls()), ([], []))

    def test_same_key_every_time(self):
        self.open()
        first = self.map()["key"]
        self.run_tool("close", "vol")
        self.open()
        self.assertEqual(self.map()["key"], first)

    def test_flags(self):
        self.open("vol", "--readonly", "--allow-discards")
        self.assertEqual(self.map()["flags"], 3)

    def test_uneven_disk(self):
        os.truncate(self.disk, 40 * MIB + 512 * 9)
        self.open()
        self.assertEqual(self.map()["sectors"], (24 * MIB + 4096) // 512)

    def test_double_open(self):
        self.open()
        before = self.map()
        self.assertIn("already exists", self.open(want=1))
        self.assertIn("in use", self.open("other", want=1))
        self.assertEqual((self.maps(), self.map()), (["vol"], before))
        self.run_tool("close", "vol")
        self.run_tool("close", "vol", want=1)
        self.open("other")

    def test_wrong_passphrase(self):
        self.write("wrong", b"incorrect horse")
        self.assertIn("nothing opens it", self.open(key="wrong", want=3))
        self.assertEqual((self.maps(), self.calls()), ([], ["info"]))

    def test_another_mac(self):
        os.unlink(os.path.join(self.mock, "uid"))
        self.assertIn("refused", self.open(want=4))
        self.assertEqual(self.maps(), [])

    def test_guard_refusal_on_open(self):
        self.inject("load", errno.ECANCELED)
        self.assertIn("xart_guard, not the Secure Enclave", self.open(want=1))
        self.assertEqual(self.maps(), [])
        self.inject("verify", errno.ECANCELED)
        out = self.run_tool("open", "--test", "--key-file", self.path("pass"), self.disk, want=1)
        self.assertIn("xart_guard, not the Secure Enclave", out)

    def test_nothing_left_behind(self):
        for op, error in [("load", errno.EIO), ("load", errno.ENXIO), ("resume", errno.EINVAL)]:
            with self.subTest(op=op):
                self.inject(op, error)
                self.open(want=1)
                self.assertEqual(self.maps(), [])
        self.open()

    def test_only_checking(self):
        self.run_tool("open", "--test", "--key-file", self.path("pass"), self.disk)
        self.assertEqual((self.maps(), self.calls()), ([], ["info", "verify"]))
        self.inject("verify", errno.EKEYREJECTED)
        self.run_tool("open", "--test", "--key-file", self.path("pass"), self.disk, want=4)

    def test_passphrase_from_stdin(self):
        self.run_tool("open", "--key-file", "-", self.disk, "vol", stdin=b"correct horse")
        self.assertEqual(self.maps(), ["vol"])

    def at_a_terminal(self):
        pid, tty = pty.fork()
        if not pid:
            os.environ["MOCK_DIR"] = self.mock
            os.execv(TOOL, [TOOL, "open", self.disk, "vol"])
        self.addCleanup(os.close, tty)
        return pid, tty

    def test_interrupted_question(self):
        pid, tty = self.at_a_terminal()
        said = b""
        while not said.endswith(b"Passphrase: "):
            said += os.read(tty, 1024)
        self.assertFalse(termios.tcgetattr(tty)[3] & termios.ECHO)
        os.write(tty, b"corr\x03")
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), 130)
        self.assertTrue(termios.tcgetattr(tty)[3] & termios.ECHO)
        self.assertEqual((self.maps(), self.calls()), ([], ["info"]))

    def test_passphrase_from_the_terminal(self):
        pid, tty = self.at_a_terminal()
        said = b""
        for answer in (b"wrong\n", b"correct horse\n"):
            while not said.endswith(b"Passphrase: "):
                said += os.read(tty, 1024)
            os.write(tty, answer)
            said += b"\n"
        try:
            while chunk := os.read(tty, 1024):
                said += chunk
        except OSError:
            pass
        self.assertEqual(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), 0, said)
        self.assertNotIn(b"horse", said)
        self.assertEqual(self.maps(), ["vol"])

    def read_until_prompt(self, tty, needle, timeout=15):
        said = b""
        deadline = os.times().elapsed + timeout
        while needle not in said:
            rem = deadline - os.times().elapsed
            if rem <= 0:
                break
            if not select.select([tty], [], [], rem)[0]:
                break
            try:
                chunk = os.read(tty, 1024)
            except OSError as exc:
                if exc.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            said += chunk
        return said

    def test_passphrase_without_a_controlling_terminal(self):
        """As in a mkinitcpio initramfs, where /dev/tty cannot be opened."""
        tty, theirs = pty.openpty()
        self.addCleanup(os.close, tty)
        run = subprocess.Popen([TOOL, "open", self.disk, "vol"], stdin=theirs, stdout=theirs,
                               stderr=theirs, start_new_session=True,
                               env={**os.environ, "MOCK_DIR": self.mock})
        os.close(theirs)
        said = self.read_until_prompt(tty, b"Passphrase: ")
        if b"Passphrase: " in said:
            self.assertFalse(termios.tcgetattr(tty)[3] & termios.ECHO)
            os.write(tty, b"wrong\n")
            said += self.read_until_prompt(tty, b"Passphrase: ")
            if said.count(b"Passphrase: ") >= 2:
                self.assertFalse(termios.tcgetattr(tty)[3] & termios.ECHO)
                os.write(tty, b"correct horse\n")
            said += self.read_until_prompt(tty, b"\0")
        self.assertEqual(run.wait(timeout=60), 0, said)
        self.assertTrue(termios.tcgetattr(tty)[3] & termios.ECHO)
        self.assertNotIn(b"horse", said)
        self.assertEqual(self.maps(), ["vol"])
        self.run_tool("close", "vol")

        # EOF on stdin without a controlling terminal must still restore ECHO cleanly.
        tty_eof, theirs_eof = pty.openpty()
        self.addCleanup(os.close, tty_eof)
        run_eof = subprocess.Popen([TOOL, "open", self.disk, "vol"], stdin=theirs_eof,
                                   stdout=theirs_eof, stderr=theirs_eof,
                                   start_new_session=True,
                                   env={**os.environ, "MOCK_DIR": self.mock})
        os.close(theirs_eof)
        said_eof = self.read_until_prompt(tty_eof, b"Passphrase: ")
        self.assertIn(b"Passphrase: ", said_eof)
        self.assertFalse(termios.tcgetattr(tty_eof)[3] & termios.ECHO)
        os.write(tty_eof, b"\x04")
        said_eof += self.read_until_prompt(tty_eof, b"\0")
        self.assertEqual(run_eof.wait(timeout=60), 3, said_eof)
        self.assertTrue(termios.tcgetattr(tty_eof)[3] & termios.ECHO)
        self.assertEqual(self.maps(), [])

        # Read-only tty on stdin without a controlling terminal still prompts on stderr.
        tty_ro, theirs_ro = pty.openpty()
        self.addCleanup(os.close, tty_ro)
        ro_in = os.open(os.ttyname(theirs_ro), os.O_RDONLY | os.O_NOCTTY)
        run_ro = subprocess.Popen([TOOL, "open", self.disk, "vol"], stdin=ro_in,
                                  stdout=theirs_ro, stderr=theirs_ro,
                                  start_new_session=True,
                                  env={**os.environ, "MOCK_DIR": self.mock})
        os.close(ro_in)
        os.close(theirs_ro)
        said_ro = self.read_until_prompt(tty_ro, b"Passphrase: ")
        self.assertIn(b"Passphrase: ", said_ro)
        self.assertFalse(termios.tcgetattr(tty_ro)[3] & termios.ECHO)
        os.write(tty_ro, b"correct horse\n")
        said_ro += self.read_until_prompt(tty_ro, b"\0")
        self.assertEqual(run_ro.wait(timeout=60), 0, said_ro)
        self.assertTrue(termios.tcgetattr(tty_ro)[3] & termios.ECHO)
        self.assertNotIn(b"horse", said_ro)
        self.assertEqual(self.maps(), ["vol"])

    def test_close_only_ours(self):
        self.assertIn("no such mapping", self.run_tool("close", "nothing", want=1))
        with open(os.path.join(self.mock, "map-root"), "wb") as f:
            f.write(MAP.pack(b"CRYPT-LUKS2-1234", 0, 1, 1, 0, 0, 0, 0, bytes(32)))
        self.assertIn("not a Secure Enclave", self.run_tool("close", "root", want=1))
        self.assertEqual(self.maps(), ["root"])

    def test_names(self):
        for name in ("a/b", "../x", ".", "", "x" * 128, "a b", "a:b"):
            with self.subTest(name=name):
                self.open(name, want=2)
        self.assertEqual(self.calls(), [])


class Damage(Case):
    def setUp(self):
        super().setUp()
        self.format()
        self.forget_calls()

    def edit_token(self, change):
        def edit(data):
            token = next(t for t in data["tokens"].values() if t["type"] == "aurora-sep-ans")
            change(token, data)
        self.edit_metadata(edit)

    def edit_record(self, change):
        def edit(token, _):
            record = bytearray(base64.b64decode(token["key"]))
            change(record)
            token["key"] = base64.b64encode(record).decode()
        self.edit_token(edit)

    def refused(self, want):
        out = self.open(want=want)
        self.assertEqual(self.maps(), [])
        return out

    def test_changed_record_bytes(self):
        size = len(base64.b64decode(self.token()["key"]))
        for at in (16, 40, size // 2, size - 40, size - 1):
            with self.subTest(at=at):
                self.edit_record(lambda r, at=at: r.__setitem__(at, r[at] ^ 1))
                self.refused(4)
                self.edit_record(lambda r, at=at: r.__setitem__(at, r[at] ^ 1))
        self.open()

    def test_unreadable_records(self):
        good = self.token()["key"]
        for bad in ("", "AAAA", good[:-4], good + "AAAA", good[:-1], good.replace("A", "!", 1),
                    "    " + good, good + "    ", "A" * 4096, good[:100] + "\n" + good[101:]):
            with self.subTest(bad=bad[:20]):
                self.edit_token(lambda t, _, bad=bad: t.__setitem__("key", bad))
                self.assertIn("missing or damaged", self.refused(1))
        self.assertEqual(self.calls(), [])

    def test_record_of_another_volume(self):
        mine = self.token()["key"]
        self.format("--wipe")
        self.edit_token(lambda t, _: t.__setitem__("key", mine))
        self.refused(4)

    def test_newer_versions(self):
        self.edit_token(lambda t, _: t.__setitem__("version", 2))
        self.assertIn("newer", self.refused(1))
        self.edit_token(lambda t, _: t.__setitem__("version", 1))
        for name, value in [("sector_size", 512), ("iv_tweak", "8"), ("type", "other"),
                            ("integrity", {"type": "none", "journal_encryption": "none",
                                           "journal_integrity": "none"})]:
            with self.subTest(name=name):
                self.edit_metadata(lambda d, n=name, v=value: d["segments"]["0"].__setitem__(n, v))
                self.assertIn("newer", self.refused(1))
                self.format("--wipe")

    def test_missing_and_second_token(self):
        def second(token, data):
            data["tokens"]["7"] = dict(token)
        self.edit_token(second)
        self.assertIn("missing or damaged", self.refused(1))
        self.edit_metadata(lambda d: d.__setitem__("tokens", {}))
        self.assertIn("missing or damaged", self.refused(1))

    def test_offsets(self):
        for name, value in [("size", str(1 << 40)), ("size", "4608"), ("size", "0"),
                            ("offset", str(DATA_AT + 512))]:
            with self.subTest(name=name, value=value):
                self.edit_metadata(lambda d, n=name, v=value: d["segments"]["0"].__setitem__(n, v))
                self.refused(1)

    def test_stock_volume(self):
        disk = self.new_disk("stock")
        self.cryptsetup("luksFormat", "-q", "--type", "luks2", *PBKDF, disk, self.path("pass"))
        self.assertIn("use cryptsetup", self.run_tool("status", disk, want=1))
        self.assertIn("no SEP verified-boot policy tokens enrolled",
                      self.run_tool("open", "--no-fallback", disk, "vol", want=4))
        # Plain SW LUKS2 still opens via passphrase fallback (e.g. after unenroll --all).
        self.open(disk=disk)
        self.assertIn("not a Secure Enclave volume", self.run_tool("close", "vol", want=1))
        self.assertIn("not a LUKS2", self.open(disk=self.new_disk("empty"), want=1))


class StockTools(Case):
    """What cryptsetup and systemd-cryptenroll do with the volume."""

    def setUp(self):
        super().setUp()
        self.format()
        self.open()
        self.key = self.map()["key"]
        self.run_tool("close", "vol")

    def opens_with(self, key):
        self.open(key=key)
        self.assertEqual(self.map()["key"], self.key)
        self.run_tool("close", "vol")

    def test_keyslots(self):
        self.write("second", b"second")
        self.write("third", b"third")
        self.cryptsetup("isLuks", "--type", "luks2", self.disk)
        self.cryptsetup("luksAddKey", "-q", *PBKDF, "--key-file", self.path("pass"), self.disk,
                        self.path("second"))
        self.opens_with("second")
        self.cryptsetup("luksChangeKey", "-q", *PBKDF, "--key-file", self.path("second"), self.disk,
                        self.path("third"))
        self.opens_with("third")
        self.open(key="second", want=3)
        self.cryptsetup("luksRemoveKey", "-q", self.disk, self.path("pass"))
        self.open(key="pass", want=3)
        self.opens_with("third")
        self.token()

    def test_token_keyring(self):
        self.cryptsetup("token", "add", "--key-description", "nothing:here", self.disk)
        self.opens_with("pass")

    @unittest.skipUnless(shutil.which("systemd-cryptenroll"), "needs systemd-cryptenroll")
    def test_recovery_key(self):
        run = subprocess.run(["systemd-cryptenroll", "--recovery-key",
                              "--unlock-key-file=" + self.path("pass"), self.disk],
                             capture_output=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        key = re.search(rb"(?:[a-z]{8}-){7}[a-z]{8}", run.stdout).group()
        self.write("recovery", key)
        self.opens_with("recovery")

    def test_header_backup(self):
        self.cryptsetup("luksHeaderBackup", self.disk, "--header-backup-file", self.path("backup"))
        with open(self.disk, "r+b") as f:
            f.write(bytes(DATA_AT))
        self.open(want=1)
        self.cryptsetup("luksHeaderRestore", "-q", self.disk, "--header-backup-file",
                        self.path("backup"))
        self.opens_with("pass")

    def test_reencrypt_and_convert(self):
        """Whatever they do to the header, the data stays, and a header backup brings it back."""
        with open(self.disk, "r+b") as f:
            f.seek(DATA_AT)
            f.write(os.urandom(MIB))
        data = self.read("disk")[DATA_AT:]
        self.cryptsetup("luksHeaderBackup", self.disk, "--header-backup-file", self.path("backup"))
        aes = ["--cipher", "aes-xts-plain64"]
        offline = "--force-offline-reencrypt"
        for args, says in [(["reencrypt", "--init-only"], None),
                           (["reencrypt", offline], None),
                           (["reencrypt", *aes, "--init-only"], "restore its backup"),
                           (["reencrypt", *aes, "--resilience", "none", offline],
                            "restore its backup"),
                           (["reencrypt", "--decrypt", offline, "--header", self.path("detached")],
                            "not a LUKS2"),
                           (["convert", "--type", "luks1"], None)]:
            with self.subTest(args=args):
                run = subprocess.run(["cryptsetup", "-q", *args, "--key-file", self.path("pass"),
                                      self.disk], capture_output=True, stdin=subprocess.DEVNULL,
                                     timeout=60)
                self.assertTrue(run.returncode or "--init-only" in args)
                self.assertEqual(self.read("disk")[DATA_AT:], data)
                if says:
                    self.assertIn(says, self.open(want=1))
                    self.cryptsetup("luksHeaderRestore", "-q", self.disk, "--header-backup-file",
                                    self.path("backup"))
                self.opens_with("pass")
                self.assertEqual(self.read("disk")[DATA_AT:], data)


class Probe(Case):
    def test_probe(self):
        file = self.path("probe")
        self.assertIn("PASS create", self.run_tool("probe", "create", file))
        self.assertEqual(os.stat(file).st_mode & 0o777, 0o600)
        self.forget_calls()
        self.assertIn("PASS open", self.run_tool("probe", "check", file))
        self.assertEqual((self.calls(), self.answers()), (["info", "verify"], ["opened"]))
        self.run_tool("probe", "create", file, want=1)
        self.assertNotIn("create", self.calls())

    def test_one_refusal_a_run(self):
        """The enclave may count them."""
        file = self.path("probe")
        self.run_tool("probe", "create", file)
        for args in (["refuse", file], ["altered", file, "kek-middle"], ["altered", file, "kek-end"],
                     ["altered", file, "vek-middle"], ["altered", file, "vek-end"]):
            with self.subTest(args=args):
                self.forget_calls()
                out = self.run_tool("probe", *args)
                self.assertEqual((out.count("PASS"), out.count("FAIL")), (4, 0), out)
                self.assertEqual(self.answers(), ["opened", "refused", "opened"])

    def test_probe_stops_at_the_first_surprise(self):
        file = self.path("probe")
        self.run_tool("probe", "create", file)
        for args in (["refuse", file], ["altered", file, "vek-end"]):
            for good, answers in enumerate([[], ["opened"], ["opened"], ["opened", "refused"]]):
                with self.subTest(args=args, good=good):
                    self.forget_calls()
                    self.inject("verify", errno.EIO, skip=good)
                    out = self.run_tool("probe", *args, want=1)
                    self.assertEqual((out.count("PASS"), out.count("FAIL")), (good, 1), out)
                    self.assertEqual(self.calls(), ["info"] + ["verify"] * (good + 1))
                    self.assertEqual(self.answers(), answers)

    def test_no_wrong_input_for_another_mac(self):
        """An enclave that does not open the good pair must see no bad one after it."""
        file = self.path("probe")
        self.run_tool("probe", "create", file)
        os.unlink(os.path.join(self.mock, "uid"))
        self.forget_calls()
        self.assertIn("FAIL open", self.run_tool("probe", "refuse", file, want=1))
        self.assertEqual(self.answers(), ["refused"])

    def test_probe_sees_a_bad_enclave(self):
        file = self.path("probe")
        self.inject("create", errno.EPERM)
        self.assertIn("FAIL create", self.run_tool("probe", "create", file, want=1))
        self.assertFalse(os.path.exists(file))
        self.run_tool("probe", "create", file)
        os.unlink(os.path.join(self.mock, "uid"))
        self.assertIn("FAIL open", self.run_tool("probe", "check", file, want=1))
        self.write("junk", b"junk")
        self.run_tool("probe", "check", self.path("junk"), want=1)


class Usage(Case):
    def test_usage(self):
        for args in ([], ["nonsense"], ["format"], ["format", "a", "b"], ["open", self.disk],
                     ["open", "--test", self.disk, "vol"], ["open", "--nonsense", self.disk, "vol"],
                     ["close"], ["probe", "create"], ["probe", "nonsense", "x"],
                     ["probe", "altered", "x"], ["probe", "altered", "x", "nonsense"],
                     ["probe", "refuse", "x", "kek-end"], ["format", self.disk],
                     ["format", "--experimental", "--pbkdf2-iterations", "999", self.disk],
                     ["format", "--experimental", "--pbkdf2-iterations", "-1", self.disk],
                     ["format", "--experimental", "--key-file", "-", self.disk]):
            with self.subTest(args=args):
                self.run_tool(*args, want=2)
        self.assertEqual(self.calls(), [])
        self.assertIn("usage", self.run_tool("--help"))

    def test_status(self):
        self.assertIn("version 1", self.run_tool("status"))
        self.inject("info", errno.ENODEV)
        self.assertIn("none", self.run_tool("status", want=1))
        self.format()
        before = self.calls()
        out = self.run_tool("status", self.disk)
        self.assertIn("300 + 346 bytes", out)
        self.assertRegex(out, r"keyslots: +1")
        self.assertEqual(self.calls(), before)


if __name__ == "__main__":
    unittest.main()
