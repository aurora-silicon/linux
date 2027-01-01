# SPDX-License-Identifier: GPL-2.0
"""Exercise check cancellation and timeout with bounded native child processes."""
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

import run_checks


class CheckRunnerTest(unittest.TestCase):
	def fixture(self, root, detached=False):
		ready = root / 'ready'
		gate = root / 'gate'
		escaped = root / 'escaped'
		# If the grandchild survives its wrapper, it writes escaped only
		# after the test releases it. It will also exit by itself if the
		# test is interrupted before the gate is opened.
		child = ('from pathlib import Path; import time\n'
			 f'Path({str(ready)!r}).touch()\n'
			 f'gate = Path({str(gate)!r})\n'
			 'deadline = time.monotonic() + 8\n'
			 'while not gate.exists() and time.monotonic() < deadline:\n'
			 '    time.sleep(0.01)\n'
			 f'if gate.exists(): Path({str(escaped)!r}).touch()\n')
		parent = ('import subprocess, sys, time\n'
			  f'subprocess.Popen([sys.executable, "-c", {child!r}], start_new_session={detached!r})\n'
			  'print("wrapper output", flush=True)\n'
			  'time.sleep(15)\n')
		return [sys.executable, '-c', parent], ready, gate, escaped

	def release(self, gate, escaped):
		gate.touch()
		end = time.monotonic() + 0.75
		while not escaped.exists() and time.monotonic() < end:
			time.sleep(0.01)
		self.assertFalse(escaped.exists(), 'timed-out check left a running descendant')

	def test_timeout_stops_descendants(self):
		with tempfile.TemporaryDirectory() as tmp:
			command, ready, gate, escaped = self.fixture(Path(tmp))
			with mock.patch.object(run_checks, 'TIMEOUT', 1.5):
				with self.assertRaises(subprocess.TimeoutExpired) as caught:
					run_checks.run_cmd(command)
			self.assertIn(b'wrapper output', caught.exception.output)
			self.assertTrue(ready.exists(), 'grandchild did not start')
			self.release(gate, escaped)

	def release_detached(self, gate, escaped):
		# The escaped group is deliberately outside the runner's
		# ownership. Let our fixture exit by itself, never kill it.
		gate.touch()
		end = time.monotonic() + 2
		while not escaped.exists() and time.monotonic() < end:
			time.sleep(0.01)
		self.assertTrue(escaped.exists(), 'detached fixture was not released')

	def test_timeout_with_detached_pipe(self):
		with tempfile.TemporaryDirectory() as tmp:
			command, ready, gate, escaped = self.fixture(Path(tmp), detached=True)
			start = time.monotonic()
			processes = []
			spawn = subprocess.Popen

			def track(*args, **kwargs):
				proc = spawn(*args, **kwargs)
				processes.append(proc)
				return proc

			try:
				with mock.patch.object(run_checks, 'TIMEOUT', 1.5), \
				     mock.patch.object(run_checks, 'CLEANUP_TIMEOUT', 0.25, create=True), \
				     mock.patch.object(run_checks.subprocess, 'Popen', side_effect=track):
					with self.assertRaises(subprocess.TimeoutExpired) as caught:
						run_checks.run_cmd(command)
				self.assertLess(time.monotonic() - start, 4)
				self.assertEqual(len(processes), 1)
				self.assertEqual(processes[0].returncode, -signal.SIGKILL)
				self.assertTrue(processes[0].stdout.closed)
				self.assertIn(b'wrapper output', caught.exception.output)
				self.assertTrue(ready.exists(), 'grandchild did not start')
				self.assertFalse(escaped.exists())
				self.release_detached(gate, escaped)
			finally:
				gate.touch()

	def interrupt_main(self, detached):
		with tempfile.TemporaryDirectory() as tmp:
			command, ready, gate, escaped = self.fixture(Path(tmp), detached=detached)
			# Interrupt only this test-owned run_checks wrapper, not the
			# test runner's own process group.
			code = ('import run_checks\n'
				f'run_checks.commands = {{"fixture": {command!r}}}\n'
				'run_checks.necessary_deps = {}\n'
				'run_checks.TIMEOUT = 5\n'
				'run_checks.CLEANUP_TIMEOUT = 0.25\n'
				'try:\n'
				'    run_checks.main([])\n'
				'except KeyboardInterrupt:\n'
				'    raise SystemExit(130)\n')
			try:
				with subprocess.Popen([sys.executable, '-c', code],
						      cwd=Path(run_checks.__file__).parent,
						      stdout=subprocess.PIPE,
						      stderr=subprocess.STDOUT) as wrapper:
					end = time.monotonic() + 3
					while not ready.exists() and time.monotonic() < end:
						time.sleep(0.01)
					self.assertTrue(ready.exists(), 'grandchild did not start')
					wrapper.send_signal(signal.SIGINT)
					output, _ = wrapper.communicate(timeout=4)
					self.assertEqual(wrapper.returncode, 130, output)
				if detached:
					self.assertFalse(escaped.exists())
					self.release_detached(gate, escaped)
				else:
					self.release(gate, escaped)
			finally:
				gate.touch()

	def test_interrupted_main_stops_descendants(self):
		self.interrupt_main(detached=False)

	def test_interrupted_main_with_detached_pipe(self):
		self.interrupt_main(detached=True)

	def test_normal_success_and_failure(self):
		run_checks.run_cmd([sys.executable, '-c', 'print("success")'])
		with self.assertRaises(subprocess.CalledProcessError) as caught:
			run_checks.run_cmd([sys.executable, '-c',
					    'import sys; print("failure"); sys.exit(7)'])
		self.assertEqual(caught.exception.returncode, 7)
		self.assertEqual(caught.exception.output, b'failure\n')


if __name__ == '__main__':
	unittest.main()
