#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
#
# This file runs some basic checks to verify kunit works.
# It is only of interest if you're making changes to KUnit itself.
#
# Copyright (C) 2021, Google LLC.
# Author: Daniel Latypov <dlatypov@google.com.com>

from concurrent import futures
import datetime
import os
import shutil
import signal
import subprocess
import sys
import textwrap
import threading
import time
from typing import Dict, List, Optional, Sequence

ABS_TOOL_PATH = os.path.abspath(os.path.dirname(__file__))
TIMEOUT = datetime.timedelta(minutes=5).total_seconds()
CLEANUP_TIMEOUT = 1.0

commands: Dict[str, Sequence[str]] = {
	'kunit_tool_test.py': ['./kunit_tool_test.py'],
	'run_checks_test.py': [sys.executable, 'run_checks_test.py'],
	'kunit smoke test': ['./kunit.py', 'run', '--kunitconfig=lib/kunit', '--build_dir=kunit_run_checks'],
	'pytype': ['/bin/sh', '-c', 'pytype *.py'],
	'mypy': ['mypy', '--config-file', 'mypy.ini', '--exclude', '_test.py$', '--exclude', 'qemu_configs/', '.'],
}

# The user might not have mypy or pytype installed, skip them if so.
# Note: you can install both via `$ pip install mypy pytype`
necessary_deps : Dict[str, str] = {
	'pytype': 'pytype',
	'mypy': 'mypy',
}

def main(argv: Sequence[str]) -> None:
	if argv:
		raise RuntimeError('This script takes no arguments')

	future_to_name: Dict[futures.Future[None], str] = {}
	cancelled = threading.Event()
	executor = futures.ThreadPoolExecutor(max_workers=len(commands))
	try:
		for name, argv in commands.items():
			if name in necessary_deps and shutil.which(necessary_deps[name]) is None:
				print(f'{name}: SKIPPED, {necessary_deps[name]} not in $PATH')
				continue
			f = executor.submit(run_cmd, argv, cancelled)
			future_to_name[f] = name

		has_failures = False
		print(f'Waiting on {len(future_to_name)} checks ({", ".join(future_to_name.values())})...')
		for f in  futures.as_completed(future_to_name.keys()):
			name = future_to_name[f]
			ex = f.exception()
			if not ex:
				print(f'{name}: PASSED')
				continue

			has_failures = True
			if isinstance(ex, subprocess.TimeoutExpired):
				print(f'{name}: TIMED OUT')
			elif isinstance(ex, subprocess.CalledProcessError):
				print(f'{name}: FAILED')
			else:
				print(f'{name}: unexpected exception: {ex}')
				continue

			output = ex.output
			if output:
				print(textwrap.indent(output.decode(), '> '))
	except BaseException:
		# Checks run in their own sessions; the terminal's Ctrl-C does
		# not reach them. Wake workers so they can stop their own group.
		cancelled.set()
		raise
	finally:
		executor.shutdown()

	if has_failures:
		sys.exit(1)


def stop_group(proc: subprocess.Popen) -> bytes:
	try:
		os.killpg(proc.pid, signal.SIGKILL)
	except ProcessLookupError:
		pass
	try:
		output, _ = proc.communicate(timeout=CLEANUP_TIMEOUT)
	except subprocess.TimeoutExpired as exc:
		# A descendant may have made its own session but kept our
		# pipe open. Do not wait for or signal that unrelated group.
		output = exc.output or b''
		if proc.stdout is not None:
			proc.stdout.close()
		try:
			proc.wait(timeout=CLEANUP_TIMEOUT)
		except subprocess.TimeoutExpired as wait_exc:
			# Even direct-child reaping must not turn cleanup into an
			# unbounded wait (e.g. uninterruptible kernel I/O).
			raise subprocess.TimeoutExpired(proc.args, CLEANUP_TIMEOUT,
							output=output) from wait_exc
	return output


def run_cmd(argv: Sequence[str], cancelled: Optional[threading.Event] = None) -> None:
	if cancelled is not None and cancelled.is_set():
		raise futures.CancelledError()
	# The KUnit wrapper launches make and QEMU. Killing just the wrapper
	# on timeout leaves descendants running (and holding output pipes).
	proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
				cwd=ABS_TOOL_PATH, start_new_session=True)
	cleanup_needed = True
	try:
		deadline = time.monotonic() + TIMEOUT
		while True:
			if cancelled is not None and cancelled.is_set():
				cleanup_needed = False
				stop_group(proc)
				raise futures.CancelledError()
			remaining = deadline - time.monotonic()
			if remaining <= 0:
				cleanup_needed = False
				output = stop_group(proc)
				raise subprocess.TimeoutExpired(argv, TIMEOUT, output=output)
			try:
				output, _ = proc.communicate(
					timeout=min(remaining, 0.2) if cancelled is not None else remaining)
				cleanup_needed = False
				break
			except subprocess.TimeoutExpired:
				continue
		if proc.returncode:
			raise subprocess.CalledProcessError(proc.returncode, argv, output=output)
	finally:
		# Popen.__exit__ waits without a timeout. Own the bounded cleanup
		# explicitly instead, including unexpected exceptions.
		try:
			if cleanup_needed:
				stop_group(proc)
		finally:
			if proc.stdout is not None:
				proc.stdout.close()

if __name__ == '__main__':
	main(sys.argv[1:])
