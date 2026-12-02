#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A render pool that pressure reclaim vacated is re-armed at SUBMIT, not at publication.

`vacate_evicted_render_pools` gives back the backing of an idle evicted client's render pool. On
NEO the pool used to be re-armed by the first publication that needed it, in the scheduler's
worker, where the pages were charged to no memory cgroup. Now:

- `Queue::enqueue` calls `Backend::provision_render` for every render command, before it prunes or
  queues anything, while the command's `VmJobGuard` holds the VM's residency lease;
- the G17 backend re-arms the context's pool there (`provision_render_pool`), under
  `client.charging(..)`, after checking its preparation lease;
- `Context::rearm_render_pool` is the only NEO caller of `ensure_backing`: publication
  (`Context::render_pool`, `build_render_pair`) only takes the pool, and a vacant one there is EIO;
- the other `ensure_backing` callers are the M5 paths (`if alloc.uat.is_m5()` / `prepare_pool_backing`).

--mutation no-submit-rearm / late-rearm / uncharged-rearm / no-lease-check / publication-rearms /
pair-rearms inject each fault and must be caught.
"""
import argparse
import re
import sys
from pathlib import Path

G17 = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'
FILES = ['queue/mod.rs', 'job.rs', 'runtime/backend.rs', 'runtime/render/prepare.rs', 'context.rs',
         'queue/render.rs', 'queue/render/parked.rs', 'freelist.rs']
MUTATIONS = ['no-submit-rearm', 'late-rearm', 'uncharged-rearm', 'no-lease-check', 'publication-rearms',
             'pair-rearms']


def sources(mutation):
    files = {name: (G17 / name).read_text() for name in FILES}

    def sub(name, old, new):
        assert old in files[name], (mutation, name, old)
        files[name] = files[name].replace(old, new, 1)

    call = '            self.backend.provision_render()?;\n'
    if mutation == 'no-submit-rearm':
        sub('queue/mod.rs', call, '')
    elif mutation == 'late-rearm':
        sub('queue/mod.rs', call, '')
        sub('queue/mod.rs', '        self.prune_frontier(other);\n',
            '        self.prune_frontier(other);\n        self.backend.provision_render()?;\n')
    elif mutation == 'uncharged-rearm':
        sub('runtime/render/prepare.rs', 'Some(client) => client.charging(rearm),', 'Some(_) => rearm(),')
    elif mutation == 'no-lease-check':
        sub('runtime/render/prepare.rs',
            '            if !lease.is_current() {\n                return Err(EAGAIN);\n            }\n            BuildResources::new(firmware)?',
            '            BuildResources::new(firmware)?')
    elif mutation == 'publication-rearms':
        sub('context.rs', '                if !alloc.uat.is_m5() && pool.vacant() {',
            '                if !alloc.uat.is_m5() {\n                    pool.ensure_backing(alloc, render_global, self.vm())?;\n                }\n                if false {')
    elif mutation == 'pair-rearms':
        sub('runtime/render/prepare.rs', '                            return Err(EIO);',
            '                            return pool.ensure_backing(&Allocator { dev: &dev, uat: &resources.uat, '
            'client: None }, &resources.global, self.context.vm());')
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
    render = enqueue.find('if let Validated::Render')
    call = enqueue.find('self.backend.provision_render()?')
    prune = enqueue.find('self.prune_frontier(index)')
    if call < 0 or render < 0 or not render < call:
        failures.append('FAIL line 0: queue/mod.rs: enqueue does not re-arm render pools for render commands')
    elif prune < 0 or call > prune:
        failures.append('FAIL line 0: queue/mod.rs: enqueue re-arms render pools after it has started to queue')

    if not re.search(r'fn provision_render\(&self\) -> Result \{ Ok\(\(\)\) \}', code['job.rs']):
        failures.append('FAIL line 0: job.rs: Backend::provision_render has no harmless default')
    backend = fn_body(code['runtime/backend.rs'], 'provision_render') or ''
    if 'self.provision_render_pool()' not in backend:
        failures.append('FAIL line 0: runtime/backend.rs: the G17 backend does not re-arm at SUBMIT')

    provision = fn_body(code['runtime/render/prepare.rs'], 'provision_render_pool') or ''
    if 'client.charging(rearm)' not in provision or 'rearm_render_pool(' not in provision:
        failures.append('FAIL line 0: runtime/render/prepare.rs: the SUBMIT re-arm is not charged to the client')
    if 'enter_preparation(' not in provision or not re.search(r'if !lease\.is_current\(\) \{\s*return Err\(EAGAIN\);', provision):
        failures.append('FAIL line 0: runtime/render/prepare.rs: the SUBMIT re-arm does not check its preparation lease')

    pool = fn_body(code['context.rs'], 'render_pool') or ''
    if 'ensure_backing(' in pool or 'return Err(EIO);' not in pool:
        failures.append('FAIL line 0: context.rs: render_pool() re-arms at publication instead of failing a vacant pool')
    rearm = fn_body(code['context.rs'], 'rearm_render_pool') or ''
    if 'ensure_backing(' not in rearm:
        failures.append('FAIL line 0: context.rs: rearm_render_pool() does not re-arm')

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
    if len(prepare_callers) != m5_helper.count('ensure_backing('):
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
    print('ok: vacated render pools are re-armed at SUBMIT under the client, publication only takes them')


if __name__ == '__main__':
    main()
