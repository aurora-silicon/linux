#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A NEO render pool owns a window of the lower dynamic range from its context's first render on.

- G17 boot splits the range (`Uat::split_lower_window`) by `freelist::split_lower` into a band for the
  queue-identity objects at its end and windows below; admission and QUEUE_LIMITS keep the variant's
  queue limit (no count derived from windows);
- windows are placed lowest first below the band's floor, never in it; a computing owner's budget
  grows the band only into space no window holds;
- QUEUE_CREATE reserves nothing; a computing owner takes its band budget at its first compute
  provisioning (`provision_backing`) and keeps it;
- QUEUE_CREATE reserves no window; the first render SUBMIT does (`provision_render_pool` through
  `Context::live_render_window`, before anything is queued), and a context that holds one keeps it:
  it is replaced only once an eviction took it, never at publication, and the pool size cannot
  change once it exists;
- every NEO render backing, the first and each re-armed one, is placed in its context's live window
  under a placement (`LowerWindow::place`) the backing keeps until it is unmapped;
- a compute pool reserves its window and its placement there before allocating pages;
- windows go below the band only, also when idle ones are evicted for a request, and the band grows
  only over space no window holds once the windows there are evicted;
- the small canonical lower objects are placed in `kernel_lower_misc_range`, never the whole range.

--mutation submit-unreserved / late-reserve / window-replaced / blocks-after-window / count-cap /
rearm-anywhere / pool-drops-window / pages-before-window / misc-in-pools / window-kept-at-close /
window-kept-unpublished inject each fault and must be caught.
"""
import argparse
import re
import sys
from pathlib import Path

ASAHI = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi'
FILES = ['g17/mod.rs', 'g17/runtime.rs', 'g17/freelist.rs', 'g17/object.rs', 'g17/context.rs', 'g17/kick.rs',
         'g17/queue/mod.rs', 'g17/queue/compute.rs', 'g17/queue/render/memory.rs', 'g17/runtime/backend.rs', 'mmu.rs',
         'g17/runtime/teardown.rs', 'g17/runtime/render/prepare.rs']
MUTATIONS = ['submit-unreserved', 'late-reserve', 'window-replaced', 'blocks-after-window', 'count-cap',
             'rearm-anywhere', 'pool-drops-window', 'pages-before-window', 'misc-in-pools', 'window-in-band',
             'band-over-window', 'create-reserves', 'unbudgeted-owner', 'budget-replaced', 'window-kept-at-close',
             'window-kept-unpublished']
RESERVE = '        let window = self.place_lower(&uat, || self.context.live_render_window(&uat, &mut claim))?;\n'


def sources(mutation):
    files = {name: (ASAHI / name).read_text() for name in FILES}

    def sub(name, old, new):
        assert old in files[name], (mutation, name, old)
        files[name] = files[name].replace(old, new, 1)

    if mutation == 'submit-unreserved':
        sub('g17/runtime/render/prepare.rs', RESERVE, '')
    elif mutation == 'late-reserve':
        sub('g17/context.rs', '        let window = if plan.is_none() { self.render_window.lock().clone() } else { None };',
            '        let window = if plan.is_none() { Some(Arc::new(Window::render(alloc.uat, self.render_blocks())?, '
            'GFP_KERNEL)?) } else { None };')
    elif mutation == 'window-replaced':
        sub('g17/context.rs', '                if window.live() {', '                if false {')
    elif mutation == 'blocks-after-window':
        sub('g17/context.rs', ' || self.render_window.lock().is_some() {', ' {')
    elif mutation == 'count-cap':
        sub('g17/mod.rs', '            max_queues: kick::queue_limit(self.shared.variant.qid_floor),',
            '            max_queues: split_windows(&self.shared),')
    elif mutation == 'rearm-anywhere':
        sub('g17/freelist.rs', '        let (backing, [global, client]) = alloc.lower_with_aliases(\n            window.range(),',
            '        let (backing, [global, client]) = alloc.lower_with_aliases(\n            alloc.uat.kernel_lower_dynamic_range(),')
    elif mutation == 'pool-drops-window':
        sub('g17/freelist.rs', '            placement: Some(placement),', '            placement: None,')
    elif mutation == 'pages-before-window':
        sub('g17/freelist.rs', '        let window = Window::reserve(alloc.uat, size)?;\n',
            '')
        sub('g17/freelist.rs', '        let backing = alloc.lower_in(\n            window.range(),',
            '        let backing = alloc.lower_in(\n            alloc.uat.kernel_lower_dynamic_range(),')
    elif mutation == 'window-in-band':
        sub('mmu.rs', ', size, UAT_PGSZ as u64, 0, start, floor, mm::InsertMode::Evict)',
            ', size, UAT_PGSZ as u64, 0, start, u64::MAX, mm::InsertMode::Evict)')
    elif mutation == 'band-over-window':
        sub('mmu.rs', '        if self.windows.first_overlap(floor..self.floor)?.is_some() {', '        if false {')
    elif mutation == 'create-reserves':
        sub('g17/runtime.rs', '        let context = Arc::new(\n            Context::new(',
            '        let _budget = uat.reserve_lower_budget(1)?;\n        let context = Arc::new(\n            Context::new(')
    elif mutation == 'unbudgeted-owner':
        sub('g17/runtime.rs', '            self.context.reserve_compute_budget(', '            let _ = (')
    elif mutation == 'budget-replaced':
        sub('g17/context.rs', '        if budget.is_none() {\n            *budget = Some(', '        if true {\n            *budget = Some(')
    elif mutation == 'window-kept-unpublished':
        sub('g17/context.rs', '        self.release_render_window();\n    }', '    }')
    elif mutation == 'window-kept-at-close':
        sub('g17/runtime/teardown.rs', '                context.release_render_window();\n', '')
    elif mutation == 'misc-in-pools':
        sub('g17/kick.rs', 'alloc.uat.kernel_lower_misc_range()', 'alloc.uat.kernel_lower_dynamic_range()')
    return files


def strip(text):
    return '\n'.join(line.split('//')[0] for line in text.split('\n'))


def fn_body(code, name):
    """The text of `fn name` up to the next `fn` at the same indent."""
    m = re.search(r'\n([ \t]*)(pub(\([^)]*\))? )?fn ' + name + r'\b', code)
    if not m:
        return None
    end = re.search(r'\n' + m.group(1) + r'(pub(\([^)]*\))? )?(const )?fn ', code[m.end():])
    return code[m.end():m.end() + end.start()] if end else code[m.end():]


def check(files):
    failures = []
    code = {name: strip(text) for name, text in files.items()}

    def fail(name, what):
        failures.append(f'FAIL line 0: {name}: {what}')

    boot = code['g17/mod.rs']
    if 'freelist::split_lower(' not in boot or 'uat.split_lower_window(split.fixed_bytes)?' not in boot:
        fail('g17/mod.rs', 'boot does not split the lower range by split_lower')
    if 'max_queues: kick::queue_limit(self.shared.variant.qid_floor),' not in (fn_body(boot, 'queue_limits') or ''):
        fail('g17/mod.rs', 'QUEUE_LIMITS is not the variant\'s queue limit')
    if not re.search(r'admission: admission::Pool::\w+\(\s*kick::queue_limit\(variant\.qid_floor\),', code['g17/runtime.rs']):
        fail('g17/runtime.rs', 'admission is not the variant\'s queue limit')

    runtime = code['g17/runtime.rs']
    create = runtime[runtime.find('pub(super) fn new('):]
    create = create[:create.find('Context::new(')]
    if 'Window::render(' in create or 'reserve_lower_budget(' in create or 'reserve_compute_budget(' in create:
        fail('g17/runtime.rs', 'QUEUE_CREATE reserves lower VA')
    backing = fn_body(runtime, 'try_provision_backing') or ''
    budget, ring = backing.find('self.context.reserve_compute_budget('), backing.find('DescriptorRing::new(')
    if budget < 0 or ring < 0 or budget > ring:
        fail('g17/runtime.rs', 'an owner\'s compute objects are allocated without its band budget')
    if runtime.count('reserve_compute_budget(') != 1:
        fail('g17/runtime.rs', 'a band budget is taken outside the first compute provisioning')
    budget_fn = fn_body(code['g17/context.rs'], 'reserve_compute_budget') or ''
    guard, take = budget_fn.find('if budget.is_none()'), budget_fn.find('reserve_lower_budget(')
    if guard < 0 or take < 0 or guard > take:
        fail('g17/context.rs', 'an owner\'s band budget can be replaced')
    window_fn = fn_body(code['mmu.rs'], 'reserve_window') or ''
    if ('let (start, floor) = (self.start, self.floor);' not in window_fn
            or '0, start, floor, mm::InsertMode::Low)' not in window_fn
            or '0, start, floor, mm::InsertMode::Evict)' not in window_fn
            or 'self.evict_for(size, start..floor)?' not in window_fn):
        fail('mmu.rs', 'a window can be placed in the band of small objects')
    band_fn = fn_body(code['mmu.rs'], 'reserve_budget') or ''
    # Checked before growing, and again after evicting the windows there.
    if (band_fn.count('self.windows.first_overlap(floor..self.floor)?.is_some()') != 2
            or 'self.evict_for(self.floor - floor, floor..self.floor)?' not in band_fn):
        fail('mmu.rs', 'the band can grow over a window')

    submit = fn_body(code['g17/queue/mod.rs'], 'submit') or ''
    call, first = submit.find('self.backend.provision_render()?'), submit.find('self.enqueue(')
    provision = fn_body(code['g17/runtime/render/prepare.rs'], 'provision_render_pool') or ''
    if (call < 0 or 'room[Engine::Render.index()] != 0' not in submit
            or 'self.provision_render_pool()' not in (fn_body(code['g17/runtime/backend.rs'], 'provision_render') or '')
            or 'self.context.live_render_window(&uat, &mut claim)' not in provision):
        fail('g17/queue/mod.rs', 'a render SUBMIT does not reserve its context\'s window')
    elif first < 0 or call > first:
        fail('g17/queue/mod.rs', 'the window is reserved after the SUBMIT started to queue')
    if 'live_render_window' in (fn_body(code['g17/queue/mod.rs'], 'enqueue') or ''):
        fail('g17/queue/mod.rs', 'the window is reserved per command, after earlier ones were queued')

    context = code['g17/context.rs']
    if 'Window::render(' in (fn_body(context, 'render_pool') or '') or context.count('Window::render(') != 1:
        fail('g17/context.rs', 'a window is reserved outside a SUBMIT')
    reserve = fn_body(context, 'live_render_window') or ''
    guard, keep, store = reserve.find('if window.live()'), reserve.find('return Ok(window);'), reserve.find('Window::render(')
    if guard < 0 or keep < 0 or store < 0 or not guard < keep < store:
        fail('g17/context.rs', 'a context\'s window can be replaced while no eviction took it')
    if 'self.render_window.lock().is_some()' not in (fn_body(context, 'reserve_render_blocks') or ''):
        fail('g17/context.rs', 'the pool size can change after its window is reserved')

    freelist = code['g17/freelist.rs']
    render_new = fn_body(freelist[freelist.find('impl RenderBacking'):], 'new') or ''
    if 'lower_with_aliases(\n            window.range(),' not in render_new:
        fail('g17/freelist.rs', 'a render backing is not placed in its context\'s window')
    placed, mapped = render_new.find('window.0.place()?'), render_new.find('lower_with_aliases(')
    if placed < 0 or placed > mapped or 'placement: Some(placement),' not in render_new:
        fail('g17/freelist.rs', 'a render backing does not keep its place in the window until it is unmapped')
    if 'window.ok_or(EINVAL)?' not in (fn_body(freelist, 'ensure_backing') or '') \
            or 'Some(&window)' not in provision:
        fail('g17/freelist.rs', 'a re-arm does not place in the context\'s live window')
    pages = fn_body(freelist[freelist.find('impl Pages {'):], 'new') or ''
    window, place, alloc = pages.find('Window::reserve('), pages.find('window.0.place()'), pages.find('alloc.lower_in(')
    if window < 0 or alloc < 0 or place < 0 or not window < place < alloc or 'window.range()' not in pages:
        fail('g17/freelist.rs', 'a compute pool allocates pages before, or outside, its window')

    # Compute bindings, or a cancelled job's inputs, may keep a closed context alive: its window
    # goes with its pool, published or not.
    finish = fn_body(code['g17/runtime/teardown.rs'], 'finish') or ''
    if 'context.release_render_window();' not in finish:
        fail('g17/runtime/teardown.rs', 'a closed context keeps its render window')
    if 'self.release_render_window();' not in (fn_body(code['g17/context.rs'], 'release_unpublished') or ''):
        fail('g17/context.rs', 'a context closed before publication keeps its render window')
    for name in ('g17/kick.rs', 'g17/queue/compute.rs', 'g17/queue/render/memory.rs'):
        if 'kernel_lower_dynamic_range()' in code[name]:
            fail(name, 'a small lower object is placed over the whole range, pool windows included')
    if 'kernel_lower_misc_range()' not in (fn_body(code['g17/object.rs'], 'lower') or ''):
        fail('g17/object.rs', 'Allocator::lower places over the whole range')
    if 'lower_floor' not in (fn_body(code['mmu.rs'], 'kernel_lower_misc_range') or ''):
        fail('mmu.rs', 'the misc range does not follow the split')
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
    print('ok: a NEO render pool places every backing in its context\'s window, reserved at the first render SUBMIT and kept')


if __name__ == '__main__':
    main()
