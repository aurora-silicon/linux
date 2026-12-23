# SPDX-License-Identifier: GPL-2.0-only
"""The first use of an existing identity keybag runs in the boot policy window.

After a boot policy change the enclave rewrites one existing session record
at the keybag's first use: the first unlock, or Touch ID's DESIGNATE_KEYBAG
when Touch ID comes up first (https://github.com/aurora-silicon/linux/issues/1190). The xART guard lets that rewrite
through only inside crate::xart_guard::policy_window, so every designate of
a keybag that already existed has to run in it.
"""
from pathlib import Path
import re
import unittest

APPLE = Path(__file__).resolve().parents[3] / "drivers/soc/apple"
DESIGNATE = "sks_designate_user_keybag("
PREPARE = "sks_prepare_identity_refkey("


def function(text, name):
    """The source of `fn name`, from its signature to its closing brace."""
    match = re.search(rf"\bfn {name}\b", text)
    if match is None:
        raise AssertionError(f"fn {name} not found")
    opening = text.index("{", match.end())
    depth, end = 1, opening + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[match.start():end]


def functions(text):
    """(name, start, end) of every fn with a body."""
    found = []
    for match in re.finditer(r"\bfn (\w+)\b[^;{]*\{", text):
        depth, end = 1, match.end()
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        found.append((match.group(1), match.start(), end))
    return found


def calls(name):
    """(file, caller, caller's source, offset of the call in it) per call."""
    found = []
    for path in sorted(APPLE.glob("*.rs")):
        text = path.read_text()
        spans = functions(text)
        for match in re.finditer(re.escape(name), text):
            if text[max(0, match.start() - 3):match.start()] == "fn ":
                continue
            # The innermost function around the call.
            caller, start, end = max(
                (s for s in spans if s[1] < match.start() < s[2]),
                key=lambda s: s[1])
            found.append((path.name, caller, text[start:end],
                          match.start() - start))
    return found


def statement(body, at):
    """The statement around offset `at`: from the previous `;`, `{` or `}`."""
    start = max(body.rfind(c, 0, at) for c in ";{}")
    # A closure opened inside the statement does not end it.
    while body[start] == "{" and body[start - 3:start].strip().endswith("||"):
        start = max(body.rfind(c, 0, start) for c in ";{}")
    return body[start + 1:at]


class PolicyWindowTests(unittest.TestCase):
    def setUp(self):
        self.sbio = (APPLE / "sbio.rs").read_text()
        self.activate = function(self.sbio, "activate_touchid")

    def test_touchid_designates_inside_the_window(self):
        at = self.activate.index(DESIGNATE)
        self.assertIn("crate::xart_guard::policy_window(", statement(self.activate, at))

    def test_touchid_designates_before_the_ref_key_can_be_created(self):
        # Creating the machine ref-key closes the window for the boot.
        self.assertLess(self.activate.index(DESIGNATE),
                        self.activate.index("sks_machine_refkey("))

    def test_touchid_designates_a_keybag_that_already_existed(self):
        recovered = self.activate.index("sks_recover(&stored)")
        self.assertLess(recovered, self.activate.index(DESIGNATE))
        self.assertNotIn("sks_provision_identity_keybag(", self.activate)

    def test_no_other_path_designates_outside_a_window(self):
        # A new designate of an existing keybag needs the window too; add it
        # here once it runs in one.
        sites = {(f, outer) for f, outer, _body, _at in calls(DESIGNATE)}
        self.assertEqual(sites, {("sbio.rs", "activate_touchid"),
                                 ("refkey.rs", "sks_prepare_identity_refkey")})
        # The ref-key path designates inside its own unlock's window, or
        # after a ref-key create has closed the window for the boot.
        callers = calls(PREPARE)
        self.assertTrue(callers)
        deferred = set()
        for f, outer, body, at in callers:
            with self.subTest(caller=outer):
                before = body[:at]
                if outer in {"refkey_unseal_cached", "attest_cached_machine"}:
                    self.assertEqual(f, "refkey.rs")
                    self.assertIn("let unlock = ||", before)
                    self.assertNotIn("crate::xart_guard::policy_window(", before)
                    self.assert_unlock_runs_in_the_window_or_the_initrd(body[at:])
                    deferred.add(outer)
                    continue
                if ("crate::xart_guard::policy_window(" in before
                        or "crate::xart_guard::close_policy_window(" in before):
                    continue
                self.fail(f"{f}: {outer} designates outside a policy window")
        self.assertEqual(deferred, {"refkey_unseal_cached", "attest_cached_machine"})

    def assert_unlock_runs_in_the_window_or_the_initrd(self, after):
        """`unlock` is run twice: in the window, or bare in the initrd.

        The trusted-key-only initrd attach (keystore_only) leaves the boot's
        one window to the real root: "Do not consume the real root's one
        policy window in the initrd". Its designate runs with the window
        shut, where the guard lets no existing session record be rewritten.
        """
        uses = re.findall(r"\bunlock\b(?!\s*=)", after)
        self.assertEqual(len(uses), 2)
        self.assertRegex(
            after,
            r"if self\.keystore_only\.load\(Relaxed\) \{\s*"
            r"unlock\(\)\s*"
            r"\} else \{\s*"
            r"crate::xart_guard::policy_window\(unlock\)\s*"
            r"\}")


class SnapshotWindowTests(unittest.TestCase):
    """Copying the identity keybag rewrites the locker its setup did.

    https://github.com/aurora-silicon/linux/issues/7745: the guard refused the
    copy that ends an enrolment, because only the setup's copy had a window.
    """

    def setUp(self):
        self.sks = (APPLE / "sks.rs").read_text()

    def test_the_identity_keybag_is_copied_in_the_snapshot_window(self):
        resnapshot = function(self.sks, "resnapshot_identity_keybag")
        self.assertIn("self.sks_send_snapshot(special)", resnapshot)
        self.assertNotIn("sks_req_copy_keybag_special(", resnapshot)
        send = function(self.sks, "sks_send_snapshot")
        self.assertIn("sks_req_copy_keybag_special(special)", send)
        self.assertIn("GuardWindow::Snapshot", send)

    def test_nothing_else_runs_in_the_snapshot_window(self):
        self.assertEqual({(f, outer) for f, outer, _b, _a in calls("sks_send_snapshot(")},
                         {("sks.rs", "resnapshot_identity_keybag")})
        self.assertEqual({(f, outer) for f, outer, _b, _a in calls("SnapshotWindow::open")}
                         - {("xart_guard.rs",
                             "the_snapshot_window_closes_and_keeps_the_boots_one_window")},
                         {("sks.rs", "sks_exchange_patient")})

    def test_the_window_opens_under_the_exchange_lock(self):
        # Two copies at once would otherwise close each other's window.
        exchange = function(self.sks, "sks_exchange_patient")
        self.assertLess(exchange.index("self.sks_exchange_lock.lock()"),
                        exchange.index("SnapshotWindow::open"))

    def test_lockers_are_pinned_only_once_the_keybag_is_saved(self):
        self.assertEqual({(f, outer) for f, outer, _b, _a in calls("store.pin_setup_lockers(")},
                         {("sks.rs", "sks_provision_identity_keybag")})
        provision = function(self.sks, "sks_provision_identity_keybag")
        self.assertLess(provision.index("cannot commit identity keybag"),
                        provision.index("store.pin_setup_lockers("))
        self.assertLess(provision.index("store.pin_setup_lockers("),
                        provision.index("arm_first_activation()"))


if __name__ == "__main__":
    unittest.main()
