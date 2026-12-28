#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise native CM/path replay using actual bodies and modeled router I/O."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    match = re.search(r'^(?:static )?(?:inline )?(?:int|void|bool) ' + name +
                      r'\([^;]+?\{.*?\n\}', source, re.M | re.S)
    assert match, name
    return match.group()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    paths = ['drivers/thunderbolt/path-sleep.c', 'drivers/thunderbolt/tunnel.c',
             'drivers/thunderbolt/tb-cio-sleep.c', 'drivers/thunderbolt/tb_regs.h',
             'drivers/thunderbolt/nhi.h', 'drivers/thunderbolt/tb.c',
             'drivers/thunderbolt/tunnel.h']
    src = {p: (ROOT / p).read_text() for p in paths}
    regs = re.search(r'struct tb_regs_hop \{.*?\} __packed;', src[paths[3]], re.S).group()
    # The host's sleep-in-place quirks, as the NHI driver sets them.
    quirks = '\n'.join(re.findall(r'^#define QUIRK_CIO_\w+\s+BIT\(\d+\)', src[paths[4]], re.M))
    methods = '\n'.join(function(src[paths[1]], n) for n in
                        ('tb_tunnel_sleep_prepare', 'tb_tunnel_sleep',
                         'tb_tunnel_wake', 'tb_tunnel_sleep_complete'))
    set_active = function(src[paths[6]], 'tb_tunnel_set_active')
    tb_methods = '\n'.join(function(src[paths[5]], n) for n in
                           ('tb_retire_invalid_tunnels_sw',
                            'tb_free_unplugged_children_sw',
                            'tb_free_unplugged_xdomains_sw',
                            'tb_cio_abort_cleanup',
                            'tb_complete'))
    path_src = re.sub(r'^#include.*\n', '', src[paths[0]], flags=re.M)
    cm_src = re.sub(r'^#include.*\n', '', src[paths[2]], flags=re.M)
    unit = Path(__file__).with_suffix('.c').read_text()
    for key, value in [('REGS', regs), ('QUIRKS', quirks), ('PATH', path_src),
                       ('TUNNEL_SET_ACTIVE', set_active), ('TUNNEL', methods),
                       ('CM', cm_src), ('TB', tb_methods)]:
        unit = unit.replace('/* ACTUAL_' + key + ' */', value)
    mutations = {
        'lose-partial-path': ('path->sleep_valid = true;', 'path->sleep_valid = false;'),
        'skip-hop-replay': ('&path->sleep_hops[i], TB_CFG_HOPS,', '&observed, TB_CFG_HOPS,'),
        'skip-uid-check': ('if (ret || uid != tcm->cio_host_uid)', 'if (ret)'),
        'skip-router-restore': ('ret = tb->nhi->ops->router_sleep_restore ?\n\t\t      tb->nhi->ops->router_sleep_restore(tb->nhi) : -EOPNOTSUPP;', 'ret = 0;'),
        'skip-failed-suspend-unwind': ('recover = tb_cio_wake_locked(tb, NULL);', 'recover = 0;'),
        'lost-dock-fails': ('if (ret && ret != -ENOTCONN)', 'if (ret)'),
        'replay-lost-tunnel': ('if (tb_tunnel_is_invalid(tunnel)) {', 'if (false) {'),
        'hide-lost-pci': ('*host_pci_lost = true;', '(void)host_pci_lost;'),
        'lost-router-topology': ('if (wake && port->remote->sw->is_unplugged)', 'if (false)'),
        'fail-on-left-router': ('tb_cio_retire_gone(tb->root_switch) <= 0)', 'true)'),
        'retire-answering-router': ('if (ret == -ENOTCONN || ret == -ETIMEDOUT) {',
                                    'if (!ret || ret == -ENOTCONN || ret == -ETIMEDOUT) {'),
        'retire-on-local-error': ('if (ret == -ENOTCONN || ret == -ETIMEDOUT) {', 'if (ret) {'),
        'retry-on-local-error': ('tb_cio_retire_gone(tb->root_switch) <= 0)',
                                 '!tb_cio_retire_gone(tb->root_switch))'),
        'retire-behind-dead-host': ('tb_sw_read(tb->root_switch, &id, TB_CFG_SWITCH, 0, 1) ||',
                                    'tb_sw_read(tb->root_switch, &id, TB_CFG_SWITCH, 0, 1) > 0 ||'),
        'retire-in-unwind': ('if (!host_pci_lost ||\n', 'if (false ||\n'),
        'restart-needs-saved-state': ('restarted = tcm->cio_host_slept;',
                                      'restarted = tcm->cio_router_saved;'),
        'unwind-unsaved-sleep': ('tb_warn(tb, "CIO router state not saved: %d\\n", ret);',
                                 'goto unwind;'),
        'keep-display-tunnels': ('tb_tunnel_is_dp(tunnel) || ', ''),
        'allow-host-callbacks': ('tunnel->sleep_replay = true;', 'tunnel->sleep_replay = false;'),
        'skip-system-work-drain': ('cancel_delayed_work_sync(&tcm->groups[i].release_work)', 'false'),
        'skip-pm-roles': ('ret = tb_switch_cio_pm_roles(port->remote->sw);', 'ret = 0;'),
        'save-without-state': ('if (!(tb->nhi->quirks & QUIRK_CIO_NO_ROUTER_STATE) &&\n\t    tb->nhi->ops->router_sleep_save) {', 'if (true) {'),
        'restore-failure-fatal': ('if (ret && !(tb->nhi->quirks & QUIRK_CIO_WAKE_GIVES_UP))', 'if (ret)'),
        'wait-links-long': ('QUIRK_CIO_WAKE_GIVES_UP ? cold : 30', 'QUIRK_CIO_WAKE_GIVES_UP ? 30 : 30'),
        'wait-for-no-peer': ('else if (++unplugged == cold)', 'else if (++unplugged == cold + max)'),
        'give-up-training-peer': ('if (tb_port_state(port) != TB_PORT_UNPLUGGED)', 'if (false)'),
        'count-unplugged-rounds-apart': ('\t\t\t\tunplugged = 0;\n', '\t\t\t\t(void)0;\n'),
        'drain-macos-paths': ('if (path->tb->nhi->quirks & QUIRK_CIO_MACOS_FRAMES)\n\t\treturn 0;',
                              'if (false)\n\t\treturn 0;'),
        'rewrite-unslept-hops': ('!path->sleep_lost && observed.enable', 'false && observed.enable'),
        'keep-xdomain-plugged': ('\t\txd->is_unplugged = true;\n', ''),
        'skip-xdomain-unregister': ('the host must not hold across its power cycle.\n\t */\n\ttb_domain_unregister_unplugged_xdomains(tb);\n',
                                    'the host must not hold across its power cycle.\n\t */\n'),
        'skip-device-router-xdomains': ('\t\t\ttb_cio_release_xdomains(tb, port->remote->sw);\n', ''),
        'refused-skips-rescan': ('\t\ttb_scan_switch(tb->root_switch);\n\t\tif (tcm->dp_tunnel_pending)', '\t\t(void)0;\n\t\tif (tcm->dp_tunnel_pending)'),
        'rescan-while-stopping': ('if (tcm->hotplug_active && !tcm->stopping) {\n\t\ttb_scan_switch', 'if (true) {\n\t\ttb_scan_switch'),
        'sync-dp-in-complete': ('\t\ttcm->dp_tunnel_pending = true;\n\t}', '\t\ttcm->dp_tunnel_pending = false;\n\t\ttb_tunnel_dp(tb);\n\t}'),
        'refused-skips-dp-queue': ('\t\tif (tcm->dp_tunnel_pending)\n\t\t\ttb_queue_dp_tunnels(tb);\n\t}', '\t\t(void)0;\n\t}'),
        'refused-keeps-cleanup': ('\t\t\ttcm->resume_cleanup_pending = false;\n\t\t}\n\t}\n\ttb_domain_unregister', '\t\t}\n\t}\n\ttb_domain_unregister'),
        'keep-xdomain-port': ('\t\tholder->xdomain = NULL;\n', ''),
        'clear-iterated-port': ('\t\tholder->xdomain = NULL;\n',
                                '\t\tif (port->xdomain == xd)\n\t\t\tport->xdomain = NULL;\n'),
        'unconfigure-iterated-port': ('tb_port_unconfigure_xdomain(holder);',
                                      'tb_port_unconfigure_xdomain(port);'),
        'abort-keeps-ctl-stopped': ('if (tcm->cio_ctl_stopped) {\n\t\tif (!tb->nhi->going_away)\n\t\t\ttb_ctl_start(tb->ctl);\n\t\ttcm->cio_ctl_stopped = false;\n\t}\n\ttb_switch_for_each_port',
                                    'if (false) {\n\t\tif (!tb->nhi->going_away)\n\t\t\ttb_ctl_start(tb->ctl);\n\t\ttcm->cio_ctl_stopped = false;\n\t}\n\ttb_switch_for_each_port'),
        'abort-starts-ctl-going-away': ('if (!tb->nhi->going_away)\n\t\t\ttb_ctl_start(tb->ctl);',
                                        'tb_ctl_start(tb->ctl);'),
        'abort-keeps-child-plugged': ('if (tb_port_is_null(port) && tb_port_has_remote(port))\n\t\t\ttb_cio_mark_unplugged(port->remote->sw);',
                                      '(void)port;'),
        'abort-keeps-changed': ('tcm->cio_router_saved = false;\n\ttcm->cio_host_slept = false;\n\ttcm->cio_changed = false;',
                                'tcm->cio_router_saved = false;\n\ttcm->cio_host_slept = false;'),
        'abort-skip-wake-aborted-flag': ('WRITE_ONCE(tcm->cio_wake_aborted, true);', ''),
        'abort-restores-dp-at-complete': ('if (tcm->cio_wake_aborted) {', 'if (false) {'),
        'prepare-keeps-wake-aborted': ('WRITE_ONCE(tcm->cio_wake_aborted, false);', ''),
        'abort-unplugs-twice': (
            'if (tb_port_is_null(port) && tb_port_has_remote(port))\n'
            '\t\t\ttb_cio_mark_unplugged(port->remote->sw);',
            'if (tb_port_is_null(port) && tb_port_has_remote(port))\n'
            '\t\t\ttb_sw_set_unplugged(port->remote->sw);'),
        'abort-mark-skips-recurse': (
            '\t\tif (tb_port_has_remote(port))\n\t\t\ttb_cio_mark_unplugged(port->remote->sw);\n',
            '\t\tif (false)\n\t\t\ttb_cio_mark_unplugged(port->remote->sw);\n'),
        'retire-gone-unplugs-twice': (
            '\t\t\ttb_cio_mark_unplugged(peer);\n',
            '\t\t\ttb_sw_set_unplugged(peer);\n'),
        'abort-keeps-bw-pending': (
            '\t\ttcm->cio_dp_released = false;\n'
            '\t\ttcm->cio_bw_pending = 0;\n',
            '\t\ttcm->cio_dp_released = false;\n'),
        'complete-aborted-runs-hw-cleanup': (
            '\t\t\tif (aborted) {\n\t\t\t\ttb_cio_abort_cleanup(tb);\n',
            '\t\t\tif (false) {\n\t\t\t\ttb_cio_abort_cleanup(tb);\n'),
        'complete-aborted-rescans': (
            '\t\tif (!aborted) {\n\t\t\tscoped_guard',
            '\t\tif (true) {\n\t\t\tscoped_guard'),
        'complete-aborted-runs-dp-relink': (
            '\tif (aborted)\n\t\treturn;\n',
            ''),
        'retire-sw-skip-pci-host': (
            '\t\t\ttb_pci_tunnel_deactivate_host(tunnel);\n',
            '\t\t\t(void)tunnel;\n'),
        'retire-sw-skip-usb3-host': (
            '\t\t\ttb_usb3_tunnel_deactivate_host(tunnel);\n',
            '\t\t\t(void)tunnel;\n'),
        'retire-sw-skip-dp-cancel': (
            '\t\t\ttb_dp_tunnel_cancel_dprx(tunnel);\n',
            '\t\t\t(void)tunnel;\n'),
        'retire-sw-skip-dp-notify': (
            '\t\t\ttb_dp_tunnel_notify(tunnel, false);\n',
            '\t\t\t(void)tunnel;\n'),
        'retire-sw-skip-dp-host': (
            '\t\t\ttb_dp_tunnel_deactivate_host(tunnel);\n',
            '\t\t\t(void)tunnel;\n'),
        'retire-sw-skip-uevent': (
            '\t\ttb_tunnel_set_active(tunnel, false);\n',
            '\t\ttunnel->state = TB_TUNNEL_INACTIVE;\n'),
    }
    variants = {'real': unit}
    for name, (old, new) in mutations.items():
        assert unit.count(old) == 1, name
        variants[name] = unit.replace(old, new)
    with tempfile.TemporaryDirectory(prefix='tb-cio-') as tmp:
        out = args.output or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        results = {}
        for name, text in variants.items():
            source, binary = out / (name + '.c'), out / name
            source.write_text(text)
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-D__packed=__attribute__((packed))',
                            '-D__maybe_unused=__attribute__((unused))',
                            '-D__cleanup(f)=__attribute__((cleanup(f)))',
                            '-DEXPORT_SYMBOL_FOR_MODULES(...)=',
                            '-Wno-unused-function', '-Wno-unused-parameter',
                            '-Wno-misleading-indentation', '-g', '-fsanitize=address,undefined',
                            str(source), '-o', str(binary)], check=True)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            results[name] = {'exit': run.returncode, 'stdout': run.stdout, 'stderr': run.stderr}
            assert (run.returncode == 0) == (name == 'real'), (name, results[name])
            if name == 'real':
                print(run.stdout, end='')
        (out / 'receipt.json').write_text(json.dumps({
            'sha256': {p: hashlib.sha256(s.encode()).hexdigest() for p, s in src.items()},
            'results': results}, indent=2) + '\n')
        print(f'PASS {len(mutations)} negative controls')


if __name__ == '__main__':
    main()
