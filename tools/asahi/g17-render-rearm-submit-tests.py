#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A render pool that pressure reclaim vacated is re-armed at SUBMIT, not at publication.

`vacate_evicted_render_pools` and `reclaim_idle_render_pools` give back the backing of an idle
client's render pool. On NEO the pool used to be re-armed by the first publication that needed it,
in the scheduler's worker, where the pages were charged to no memory cgroup. Now:

- `Queue::submit` calls `Backend::provision_render` once for a submission with render commands, before
  any of its commands is queued, and holds the returned `RenderClaim` until all are; `Queue::enqueue`
  hands each render command's own claim (`Backend::claim_render`) to its `Packet`;
- the G17 backend claims the context's pool there (`provision_render_pool`) and re-arms a vacant
  one in the context's live window under `client.charging(..)`, after checking its preparation
  lease;
- `RenderPool::claim` counts the claim in its storage under the backing lock and
  `RenderStorage::vacate` keeps the backing of a claimed pool, so no reclaim path empties it
  between SUBMIT and publication;
- publication (`Context::render_pool`, `build_render_pair`) only takes the pool, and a vacant one
  there is EIO;
- the other `ensure_backing` callers are the M5 paths (`if alloc.uat.is_m5()` / `prepare_pool_backing`).

--mutation no-submit-rearm / late-rearm / uncharged-rearm / no-lease-check / publication-rearms /
pair-rearms / unclaimed-vacate / claim-unlocked / claim-dropped inject each fault and must be caught.
"""
import argparse
import re
import sys
from pathlib import Path

G17 = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'
FILES = ['queue/mod.rs', 'job.rs', 'runtime/backend.rs', 'runtime/render/prepare.rs', 'context.rs',
         'queue/render.rs', 'queue/render/parked.rs', 'freelist.rs']
MUTATIONS = ['no-submit-rearm', 'late-rearm', 'unclaimed-command', 'uncharged-rearm', 'no-lease-check', 'publication-rearms',
             'pair-rearms', 'unclaimed-vacate', 'claim-unlocked', 'claim-dropped', 'unmap-wait-fails']


def sources(mutation):
    files = {name: (G17 / name).read_text() for name in FILES}

    def sub(name, old, new):
        assert old in files[name], (mutation, name, old)
        files[name] = files[name].replace(old, new, 1)

    call = '                self.backend.provision_render()?\n'
    if mutation == 'no-submit-rearm':
        sub('queue/mod.rs', call, '                None\n')
    elif mutation == 'late-rearm':
        sub('queue/mod.rs', call, '                None\n')
        sub('queue/mod.rs', '            self.backend.claim_render()\n', '            self.backend.provision_render()?\n')
    elif mutation == 'unclaimed-command':
        sub('queue/mod.rs', '            self.backend.claim_render()\n', '            None\n')
    elif mutation == 'uncharged-rearm':
        sub('runtime/render/prepare.rs', 'Some(client) => client.charging(rearm),', 'Some(_) => rearm(),')
    elif mutation == 'unmap-wait-fails':
        sub('runtime/render/prepare.rs', '.map_err(|error| if error == EBUSY { EAGAIN } else { error })?;', '?;')
    elif mutation == 'no-lease-check':
        sub('runtime/render/prepare.rs',
            '            if !lease.is_current() {\n                return Err(EAGAIN);\n            }\n            BuildResources::new(firmware)?',
            '            BuildResources::new(firmware)?')
    elif mutation == 'publication-rearms':
        sub('context.rs', '                if !alloc.uat.is_m5() && pool.vacant() {',
            '                if !alloc.uat.is_m5() {\n                    pool.ensure_backing(alloc, render_global, self.vm(), None)?;\n                }\n                if false {')
    elif mutation == 'pair-rearms':
        sub('runtime/render/prepare.rs', '                            return Err(EIO);',
            '                            return pool.ensure_backing(&Allocator { dev: &dev, uat: &resources.uat, '
            'client: None }, &resources.global, self.context.vm(), None);')
    elif mutation == 'unclaimed-vacate':
        sub('freelist.rs', '        if self.claims.load(Ordering::Acquire) != 0 {\n            return None;\n        }\n', '')
    elif mutation == 'claim-unlocked':
        sub('freelist.rs', '        let _backing = self.storage.backing.lock();\n        self.storage.claims.fetch_add(',
            '        self.storage.claims.fetch_add(')
    elif mutation == 'claim-dropped':
        sub('queue/mod.rs', '            claim,\n            render_claim,\n        )?;', '            claim,\n            None,\n        )?;')
    return files


def strip(text):
    return '\n'.join(line.split('//')[0] for line in text.split('\n'))


def fn_body(code, name):
    """The text of `fn name` up to the next `fn` at the same indent."""
    m = re.search(r'\n([ \t]*)(pub(\([^)]*\))? )?fn ' + name + r'\b', code)
    if not m:
        return None
    end = re.search(r'\n' + m.group(1) + r'(pub(\([^)]*\))? )?fn ', code[m.end():])
    return code[m.end():m.end() + end.start()] if end else code[m.end():]


def check(files):
    failures = []
    code = {name: strip(text) for name, text in files.items()}

    enqueue = fn_body(code['queue/mod.rs'], 'enqueue') or ''
    submit = fn_body(code['queue/mod.rs'], 'submit') or ''
    call, first = submit.find('self.backend.provision_render()?'), submit.find('self.enqueue(')
    if call < 0 or 'let _armed = if room[Engine::Render.index()] != 0' not in submit:
        failures.append('FAIL line 0: queue/mod.rs: a submission does not re-arm render pools for its render commands')
    elif first < 0 or call > first:
        failures.append('FAIL line 0: queue/mod.rs: the re-arm comes after the submission started to queue')
    if 'provision_render(' in enqueue:
        failures.append('FAIL line 0: queue/mod.rs: the re-arm runs per command, after earlier ones were queued')
    render, claim = enqueue.find('if let Validated::Render'), enqueue.find('self.backend.claim_render()')
    if claim < 0 or render < 0 or render > claim:
        failures.append('FAIL line 0: queue/mod.rs: a render command takes no claim on its pool')

    new = enqueue.find('Packet::new(')
    if new < 0 or not re.match(r'Packet::new\([^;]*\brender_claim,\s*\)\?;', enqueue[new:]):
        failures.append('FAIL line 0: queue/mod.rs: the packet does not hold the SUBMIT render claim')
    if not re.search(r'fn provision_render\(&self\) -> Result<Option<super::freelist::RenderClaim>> \{ Ok\(None\) \}',
                     code['job.rs']):
        failures.append('FAIL line 0: job.rs: Backend::provision_render has no harmless default')
    if '_render_claim: render_claim,' not in code['job.rs']:
        failures.append('FAIL line 0: job.rs: Packet drops its render claim')
    backend = fn_body(code['runtime/backend.rs'], 'provision_render') or ''
    if 'self.provision_render_pool()' not in backend:
        failures.append('FAIL line 0: runtime/backend.rs: the G17 backend does not re-arm at SUBMIT')

    provision = fn_body(code['runtime/render/prepare.rs'], 'provision_render_pool') or ''
    if 'client.charging(rearm)' not in provision or 'pool.ensure_backing(' not in provision:
        failures.append('FAIL line 0: runtime/render/prepare.rs: the SUBMIT re-arm is not charged to the client')
    if 'enter_preparation(' not in provision or not re.search(r'if !lease\.is_current\(\) \{\s*return Err\(EAGAIN\);', provision):
        failures.append('FAIL line 0: runtime/render/prepare.rs: the SUBMIT re-arm does not check its preparation lease')
    # ensure_backing()'s bounded wait for the vacated backing ran out: restart, outputs untouched.
    if 'if error == EBUSY { EAGAIN }' not in provision:
        failures.append('FAIL line 0: runtime/render/prepare.rs: a re-arm that waited out the unmap fails the SUBMIT')

    pool = fn_body(code['context.rs'], 'render_pool') or ''
    if 'ensure_backing(' in pool or 'return Err(EIO);' not in pool:
        failures.append('FAIL line 0: context.rs: render_pool() re-arms at publication instead of failing a vacant pool')
    if 'claim_render_pool()' not in provision:
        failures.append('FAIL line 0: runtime/render/prepare.rs: the SUBMIT does not claim the render pool')
    if 'pool.claim(window.as_deref())' not in (fn_body(code['context.rs'], 'claim_render_pool') or ''):
        failures.append('FAIL line 0: context.rs: claim_render_pool() does not claim the pool')

    vacate = fn_body(code['freelist.rs'], 'vacate') or ''
    guard, take = vacate.find('self.claims.load('), vacate.find('backing.take()')
    if guard < 0 or take < 0 or guard > take:
        failures.append('FAIL line 0: freelist.rs: vacate() empties a claimed pool')
    claim = fn_body(code['freelist.rs'], 'claim') or ''
    lock, count = claim.find('self.storage.backing.lock()'), claim.find('self.storage.claims.fetch_add(')
    if lock < 0 or count < 0 or lock > count:
        failures.append('FAIL line 0: freelist.rs: claim() is not counted under the backing lock')

    pair = fn_body(code['runtime/render/prepare.rs'], 'build_render_pair') or ''
    if 'ensure_backing(' in pair:
        failures.append('FAIL line 0: runtime/render/prepare.rs: build_render_pair re-arms at publication')

    # Every other caller is an M5 path.
    for name in ('queue/render.rs', 'queue/render/parked.rs'):
        for m in re.finditer(r'ensure_backing\(', code[name]):
            before = code[name][max(0, m.start() - 120):m.start()]
            if 'is_m5()' not in before:
                failures.append(f'FAIL line 0: {name}: ensure_backing outside an M5 path')
    prepare_callers = [m.start() for m in re.finditer(r'ensure_backing\(', code['runtime/render/prepare.rs'])]
    m5_helper = fn_body(code['runtime/render/prepare.rs'], 'prepare_pool_backing') or ''
    if len(prepare_callers) != m5_helper.count('ensure_backing(') + provision.count('ensure_backing('):
        failures.append('FAIL line 0: runtime/render/prepare.rs: ensure_backing outside prepare_pool_backing')
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    failures = check(sources(args.mutation))
    for f in failures:
        print(f)
    if failures:
        sys.exit(1)
    print('ok: vacated render pools are re-armed at SUBMIT under the client and stay claimed until publication')


if __name__ == '__main__':
    main()
