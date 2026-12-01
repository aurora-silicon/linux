#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile retained Bluetooth resume callbacks against controlled core/PCI services."""
import argparse, hashlib, json, os, re, resource, subprocess
from pathlib import Path
p = argparse.ArgumentParser()
p.add_argument('--out', required=True)
p.add_argument('--old-ref')
p.add_argument('--mutation', choices=['epoch', 'close', 'producer-fence', 'active-fence', 'board',
                                      'thaw-guard', 'xen-thaw-guard', 'wake-unwind',
                                      'endpoint-unwind', 'missed-snapshot-prepare',
                                      'latch-snapshot-prepare', 'frozen-poweroff-rollback',
                                      'skip-poweroff-resume', 'leak-poweroff-guard',
                                      'block-poweroff-runtime', 'sync-image-restore',
                                      'block-image-runtime', 'early-image-runtime', 'no-image-timeout-fence',
                                      'reopen-auto-off', 'leave-hci-suspended',
                                      'cold-device-test', 'guard-pre-image-abort',
                                      'skip-resume-on-power-update-error', 'flush-frozen-firmware',
                                      'cancel-firmware-recovery', 'close-keeps-suspend-state',
                                      'reset-after-reopen', 'suspend-after-close',
                                      'reset-without-pci-trylock', 'ignore-pending-recovery-error',
                                      'skip-resume-on-pending-power-off', 'block-failed-suspend-runtime',
                                      'early-post-notifier', 'reopen-after-power-off',
                                      'accept-power-during-reset', 'send-to-rom',
                                      'discover-while-suspended', 'lose-setup-retry',
                                      'pause-pending-start', 'consume-contended-retry',
                                      'late-tx-fence', 'late-start-publication',
                                      'leave-starting-on-error', 'drop-prepare-retry',
                                      'skip-tx-drain', 'close-suspended-rings',
                                      'lose-link-security-reply', 'skip-cmd-flush', 'keep-cmd-timer',
                                      'drop-retained-watchdog', 'keep-ncmd-timer',
                                      'rearm-cold-watchdog', 'arm-paused-ncmd', 'translate-wire-status',
                                      'lose-transport-errno', 'expire-thaw-command',
                                      'expire-rollback-command'])
a = p.parse_args()
r=Path(__file__).resolve().parents[2];o=Path(a.out);o.mkdir(parents=True,exist_ok=False);(o/'tmp').mkdir()
def extract(s,n):
 m=re.search(r'^(?:static )?(?:inline )?(?:int|void|bool|u8) '+n+r'\([^;]*?\)\n\{',s,re.M|re.S)
 if not m:raise ValueError(n)
 b=s.index('{',m.start())+1;depth=1
 while depth:depth+=(s[b]=='{')-(s[b]=='}');b+=1
 return s[m.start():b]+'\n'
s=(r/'drivers/bluetooth/hci_bcm4377.c').read_text();core=(r/'net/bluetooth/hci_sync.c').read_text();core_hci=(r/'net/bluetooth/hci_core.c').read_text()
mgmt = (r / 'net/bluetooth/mgmt.c').read_text()
hibernate = (r / 'kernel/power/hibernate.c').read_text()
names = [
    'bcm4377_reset_function', 'bcm4377_setup_retry_allowed', 'bcm4377_queue_setup_retry',
    'bcm4377_setup_retry_work',
    'bcm4377_resume_recovery_supported', 'bcm4377_resume_recovery_allowed',
    'bcm4377_resume_recovery_invalidate', 'bcm4377_resume_recovery_sync',
    'bcm4377_resume_recovery_destroy', 'bcm4377_resume_recovery_work', 'bcm4377_timeout_blocked',
    'bcm4377_hci_reset', 'bcm4377_hci_timeout', 'bcm4377_resume_recovery_stop',
    'bcm4377_resume_recovery_start',
    'bcm4377_destroy_transfer_ring', 'bcm4377_destroy_completion_ring',
    'bcm4377_hci_close_rings', 'bcm4377_hci_open', 'bcm4377_hci_close', 'bcm4377_hci_send_frame',
    'bcm4377_hci_setup_once', 'bcm4377_hci_setup',
    'bcm4377_clamp_acl_mtu', 'bcm4377_hci_post_init', 'bcm4377_hci_unregister_dev',
    'bcm4377_sleep_finish', 'bcm4377_recover_power_lost', 'bcm4377_power_lost_work',
    'bcm4377_finish_power_lost_locked',
    'bcm4377_suspend', 'bcm4377_poweroff', 'bcm4377_read_rom_ready', 'bcm4377_prepare_sleep_boot',
    'bcm4377_resume_transport', 'bcm4377_resume_common', 'bcm4377_resume',
    'bcm4377_restore', 'bcm4377_thaw', 'bcm4377_complete',
    'bcm4377_resume_noirq_common', 'bcm4377_resume_noirq', 'bcm4377_restore_noirq',
]
bodies={n:extract(s,n) for n in names};shared=[]
if a.old_ref:
 old=subprocess.check_output(['git','show',a.old_ref+':drivers/bluetooth/hci_bcm4377.c'],cwd=r,text=True)
 for n in ['bcm4377_hci_open','bcm4377_hci_close','bcm4377_hci_unregister_dev','bcm4377_suspend','bcm4377_resume']:bodies[n]=extract(old,n)
 shared=[n for n in names if 'resume_recovery' in n or n=='bcm4377_hci_timeout']
publish_start = 'hci_discovery_set_state(hdev, DISCOVERY_STARTING);'
enqueue_start = ('err = hci_cmd_sync_queue(hdev, start_discovery_sync, cmd,\n'
                 '\t\t\t\t start_discovery_complete);')
mutations={
 'epoch':('bcm4377_resume_recovery_sync','epoch == bcm4377->resume_epoch && ','' ,33),
 'close':('bcm4377_hci_close','bcm4377_resume_recovery_invalidate(bcm4377);','',18),
 'producer-fence':('bcm4377_resume_recovery_stop','cancel_work_sync(&bcm4377->resume_work);','',21),
 'active-fence':('bcm4377_resume_recovery_stop','flush_work(&bcm4377->hdev->cmd_sync_work);','',40),
 'board':('bcm4377_resume_recovery_supported','of_machine_is_compatible("apple,j493")','true',13),
 'thaw-guard': ('bcm4377_timeout_blocked', ' || pm_hibernation_image_pending()', '', 52),
 'xen-thaw-guard': ('bcm4377_thaw', 'WRITE_ONCE(bcm4377->thawing, false);', '', 54),
 'wake-unwind': ('bcm4377_suspend', 'resume_ret = bcm4377_thaw(dev);',
                 'resume_ret = bcm4377_resume_common(dev, true, false);', 56),
 'endpoint-unwind': ('bcm4377_suspend', '\n\t\tbcm4377_thaw(dev);',
                     '\n\t\tbcm4377_resume_common(dev, true, false);', 56),
 'missed-snapshot-prepare': ('bcm4377_timeout_blocked', 'pm_hibernation_image_pending()',
                             '(pm_hibernation_image_pending() && snapshot_prepare_seen)', 57),
 'latch-snapshot-prepare': ('bcm4377_timeout_blocked', 'pm_hibernation_image_pending()',
                            '(pm_hibernation_image_pending() || snapshot_prepare_seen)', 58),
 'frozen-poweroff-rollback': ('bcm4377_resume_common', 'if (bcm4377->powering_off) {',
                              'if (false) {', 59),
 'skip-poweroff-resume': ('bcm4377_recover_power_lost', 'ret = hci_resume_dev(hdev);',
                          'ret = pci_locked ? 0 : hci_resume_dev(hdev);', 60),
 'leak-poweroff-guard': ('bcm4377_restore', 'WRITE_ONCE(bcm4377->thawing, false);', '', 60),
 'block-poweroff-runtime': ('bcm4377_finish_power_lost_locked',
                            'bcm4377_resume_recovery_start(bcm4377);', '', 62),
 'sync-image-restore': ('bcm4377_resume_common', 'if (bcm4377->powering_off) {',
                        'if (true) {', 61),
 'block-image-runtime': ('bcm4377_power_lost_work', 'bcm4377_resume_recovery_start(bcm4377);', '', 61),
 'early-image-runtime': ('bcm4377_power_lost_work', 'bcm4377_recover_power_lost(bcm4377, false);',
                         'bcm4377_resume_recovery_start(bcm4377);\n'
                         '\tbcm4377_recover_power_lost(bcm4377, false);', 61),
 'no-image-timeout-fence': ('bcm4377_power_lost_work', 'flush_work(&bcm4377->hdev->cmd_timer.work);', '', 61),
 'reopen-auto-off': ('hci_reset_dev_sync', 'reopen = hdev_is_powered(hdev)', 'reopen = true', 63),
 'leave-hci-suspended': ('hci_reset_dev_sync', 'hci_clear_suspend_state(hdev);', 'return ret;', 65),
 'cold-device-test': ('bcm4377_restore', 'if (pm_hibernation_image_restored())', 'if (true)', 67),
 'guard-pre-image-abort': ('bcm4377_restore_noirq', 'bcm4377->powering_off ||',
                           'true || bcm4377->powering_off ||', 68),
 'skip-resume-on-power-update-error': ('bcm4377_recover_power_lost', 'ret = hci_resume_dev(hdev);',
                                       'if (reset_ret)\n\t\treturn reset_ret;\n'
                                       '\tret = hci_resume_dev(hdev);', 69),
 'flush-frozen-firmware': ('bcm4377_suspend', 'if (cancel_work_sync(&bcm4377->power_lost_work)) {',
                           'flush_work(&bcm4377->power_lost_work);\n\tif (false) {', (70, 71)),
 'cancel-firmware-recovery': ('bcm4377_suspend', 'ret = bcm4377_finish_power_lost_locked(bcm4377);',
                              'ret = 0;', 70),
 'close-keeps-suspend-state': ('hci_dev_close_sync', 'hci_clear_suspend_state(hdev);', '', 72),
 'reset-after-reopen': ('bcm4377_recover_power_lost', 'bcm4377->needs_reset && ', '', 73),
 'suspend-after-close': ('hci_suspend_dev',
                         'hci_req_sync_lock(hdev);\n'
                         '\t/* Close may have won the request lock after command cancellation. */\n'
                         '\tif (!hdev_is_powered(hdev) ||\n'
                         '\t    hci_dev_test_flag(hdev, HCI_UNREGISTER)) {\n'
                         '\t\thci_req_sync_unlock(hdev);\n\t\treturn 0;\n\t}',
                         'hci_req_sync_lock(hdev);', 74),
 'reset-without-pci-trylock': ('bcm4377_reset_function', '!pci_dev_trylock(pdev)', 'false', 75),
 'ignore-pending-recovery-error': ('bcm4377_suspend', 'if (ret)\n\t\t\treturn ret;', '', 76),
 'skip-resume-on-pending-power-off': ('hci_resume_dev', 'if (!hdev->suspended ||',
                                     'if (mgmt_powering_down(hdev) || !hdev->suspended ||', 83),
 'early-post-notifier': ('register_controller', 'hci_set_quirk(hdev, HCI_QUIRK_NO_SUSPEND_NOTIFIER);',
                         '', (79, 80)),
 'reopen-after-power-off': ('hci_reset_dev_sync', ' && !mgmt_powering_down(hdev)', '', 77),
 'accept-power-during-reset': ('set_powered', 'hci_dev_test_flag(hdev, HCI_POWER_RESET) ||',
                               '', 82),
 'discover-while-suspended': ('hci_start_discovery_sync', 'if (hdev->suspended)', 'if (false)',
                             (88, 89, 90, 91)),
 'lose-setup-retry': ('bcm4377_recover_power_lost', 'bcm4377_queue_setup_retry(bcm4377, 0);',
                      '(void)0;', (92, 93)),
 'pause-pending-start': ('hci_pause_discovery_sync', '!hci_discovery_active(hdev)',
                         'hdev->discovery.state == DISCOVERY_STOPPED', (94, 95, 96)),
 'consume-contended-retry': ('bcm4377_hci_open', 'ret == -EAGAIN &&', 'false &&', (100, 101, 104)),
 'late-tx-fence': ('bcm4377_suspend', 'WRITE_ONCE(bcm4377->transport_suspended, true);',
                   '', (106, 107)),
 'late-start-publication': ('queue_start_discovery', publish_start + '\n\t' + enqueue_start,
                            enqueue_start + '\n\tif (!err)\n\t\t' + publish_start, (108, 111)),
 'leave-starting-on-error': ('queue_start_discovery', 'hci_discovery_set_state(hdev, DISCOVERY_STOPPED);',
                             '', (108, 111)),
 'skip-tx-drain': ('bcm4377_suspend', 'synchronize_rcu();', '', (122, 123)),
 'close-suspended-rings': ('bcm4377_hci_close', 'if (bcm4377->transport_suspended)',
                           'if (false)', (124, 125, 126, 127)),
 'lose-link-security-reply': ('set_link_security_sync', 'if (mgmt_pending_valid(hdev, cmd))',
                              'if (!err && mgmt_pending_valid(hdev, cmd))', (132, 133, 134, 135)),
 'skip-cmd-flush': ('bcm4377_suspend', 'flush_work(&bcm4377->hdev->cmd_work);', '', (142, 143)),
 'keep-cmd-timer': ('hci_pause_cmd_timers', 'cancel_delayed_work(&hdev->cmd_timer)', 'false', (142, 143)),
 'keep-ncmd-timer': ('hci_pause_cmd_timers', 'cancel_delayed_work(&hdev->ncmd_timer)',
                     'false', (149, 150, 151)),
 'drop-retained-watchdog': ('bcm4377_resume_transport', 'hci_resume_cmd_timers(bcm4377->hdev, true);',
                            'hci_resume_cmd_timers(bcm4377->hdev, false);', (148, 149)),
 'rearm-cold-watchdog': ('bcm4377_resume_transport', '!bcm4377->needs_reset',
                         'true', (150, 151)),
 'arm-paused-ncmd': ('handle_cmd_cnt_and_timer', 'if (hdev->cmd_timers_paused)', 'if (false)', 152),
 'translate-wire-status': ('hci_cmd_sync_wait', 'err = hdev->req_result;',
                           'err = -bt_to_errno(hdev->req_result);', 154),
 'lose-transport-errno': ('hci_cmd_sync_wait', 'err = -hdev->req_result;',
                          'err = hdev->req_result;', 154),
 'expire-thaw-command': ('bcm4377_resume_common', 'flush_work(&bcm4377->hdev->cmd_timer.work);',
                         'flush_delayed_work(&bcm4377->hdev->cmd_timer);', 155),
 'expire-rollback-command': ('bcm4377_finish_power_lost_locked', 'flush_work(&bcm4377->hdev->cmd_timer.work);',
                             'flush_delayed_work(&bcm4377->hdev->cmd_timer);', 156),
 'drop-prepare-retry': ('bcm4377_hci_open', 'bcm4377_queue_setup_retry(bcm4377, HZ);',
                        '', (120, 121)),
 'send-to-rom': ('bcm4377_hci_send_frame', 'if (smp_load_acquire(&bcm4377->tx_blocked))',
                 'if (false)', (84, 85, 86, 87)),
 'block-failed-suspend-runtime': ('bcm4377_suspend', 'bcm4377_resume_recovery_start(bcm4377);', '', 27),
}
core_bodies = {n: extract(core, n) for n in (
    'hci_cmd_sync_complete', 'hci_cmd_sync_wait', '__hci_cmd_sync_result', 'hci_cmd_sync_cancel_sync', 'hci_clear_suspend_state', 'hci_dev_close_sync',
    'hci_reset_dev_sync', 'hci_inquiry_sync', 'hci_start_scan_sync',
    'hci_active_scan_sync', 'hci_start_discovery_sync',
    'hci_pause_discovery_sync', 'hci_resume_discovery_sync', 'hci_disable_ext_adv_instance_sync',
    'hci_clear_adv_sets_sync', 'hci_clear_adv_sync', 'hci_power_off_sync',
    'hci_set_powered_sync')}
core_bodies.update({n: extract(core_hci, n) for n in (
    'hci_pause_cmd_timers', 'hci_resume_cmd_timers', 'hci_send_cmd_sync', 'hci_cmd_work', 'hci_cmd_timeout', 'hci_ncmd_timeout', 'hci_cancel_cmd_sync',
    'hci_discovery_active', 'hci_discovery_set_state', 'hci_dev_do_open', 'hci_power_on',
    'hci_dev_do_close', 'hci_error_reset', 'hci_power_off', 'hci_suspend_dev', 'hci_resume_dev',
    'hci_suspend_notifier', 'hci_register_suspend_notifier')})
events = (r / 'net/bluetooth/hci_event.c').read_text()
core_bodies.update({n: extract(events, n) for n in ('handle_cmd_cnt_and_timer', 'hci_hardware_error_evt')})
core_bodies.update({n: extract(mgmt, n) for n in
                    ('settings_rsp', 'cmd_status_rsp', 'cmd_complete_rsp', '__mgmt_power_off', 'mgmt_set_powered_complete',
                     'set_powered_sync', 'set_powered', 'mgmt_powering_down', 'mgmt_bredr_support',
                     'sk_lookup', 'mgmt_auth_enable_complete', 'set_link_security_sync',
                     'set_link_security',
                     'start_discovery_sync', 'start_discovery_complete', 'queue_start_discovery',
                     'start_discovery_internal', 'start_discovery', 'start_service_discovery')})
# Run the final probe steps against the real notifier registration decision.
probe = extract(s, 'bcm4377_probe')
start = probe.index('ret = bcm4377_setup_rti(bcm4377);')
end = probe.index('if (ret < 0)', start)
core_bodies['register_controller'] = ('''static int register_controller(struct bcm4377_data *bcm4377)
{
	struct hci_dev *hdev = bcm4377->hdev;
	struct pci_dev *pdev = bcm4377->pdev;
	int ret;

''' + probe[start:end] + 'return ret;\n}\n')
if a.mutation:
    name, old, new, cases = mutations[a.mutation]
    functions = core_bodies if name in core_bodies else bodies
    assert old in functions[name]
    functions[name] = functions[name].replace(old, new, 1)
# The fixture models UP as a mask; the core uses a bit index.
core_bodies={n:v.replace('test_bit(HCI_UP,', 'test_bit(HCI_UP_INDEX,') for n,v in core_bodies.items()}
bodies['bcm4377_recover_power_lost'] = bodies['bcm4377_recover_power_lost'].replace(
    'test_bit(HCI_UP,', 'test_bit(HCI_UP_INDEX,')
fixture=(r/'tools/asahi/bcm4377-resume/fixture.h').read_text()
mgmt_header = (r / 'include/net/bluetooth/mgmt.h').read_text()
mgmt_constants = re.findall(r'^#define MGMT_STATUS_.*$', mgmt_header, re.M)
mgmt_table = re.search(r'^static const u8 mgmt_status_table\[\] = \{.*?^\};', mgmt, re.M | re.S).group()
mapping = [*mgmt_constants, mgmt_table, extract(mgmt, 'mgmt_errno_status'), extract(mgmt, 'mgmt_status')]
fixture = fixture.replace('/* MGMT STATUS MAPPING */', '\n'.join(mapping))
fixture += extract((r / 'net/bluetooth/lib.c').read_text(), 'bt_to_errno')
messages = [re.search(r'^enum bcm4377_control_message_type \{.*?^\};', s, re.M | re.S).group()]
for kind in ('transfer', 'completion'):
    pattern = rf'^struct bcm4377_destroy_{kind}_ring_msg \{{.*?^\}} __packed;'
    messages.append(re.search(pattern, s, re.M | re.S).group())
fixture = fixture.replace('/* CONTROL MESSAGES */', '\n'.join(messages))
hw_struct=re.search(r'^struct bcm4377_hw \{.*?^\};',s,re.M|re.S).group()
hw_enum=re.search(r'^enum bcm4377_chip \{.*?^\};',s,re.M|re.S).group()
hibernation_state = '\n'.join(re.findall(r'^static bool hibernation_image_(?:pending|restored);$',
                                         hibernate, re.M)) + '\n'
for name in ('pm_hibernation_image_pending', 'pm_hibernation_image_restored',
             'hibernation_clear_image_pending'):
    hibernation_state += extract(hibernate, name)
hw_table=re.search(r'^static const struct bcm4377_hw bcm4377_hw_variants\[\] = \{.*?^\};',s,re.M|re.S).group()
fixture=re.sub(r'^struct bcm4377_hw \{.*?\};',hw_struct,fixture,count=1,flags=re.M)
# The variant table names register offsets by macro; take their definitions from the driver.
hw_macros='\n'+''.join(m.group()+'\n' for name in sorted(set(re.findall(r'\b[A-Z][A-Z0-9_]+\b',hw_table))) for m in [re.search(r'^#define '+name+r'\b.*$',s,re.M)] if m)
assert 'BAR2_CONTEXT_ADDR_HI' in hw_macros,hw_macros
rom_macros = '\n'.join(re.search(r'^#define ' + name + r'\b.*$', s, re.M).group()
                       for name in ('BCM4377_BAR2_BOOTSTAGE', 'BCM4377_BAR2_RTI_STATUS',
                                    'BCM4377_PCIECFG_BAR0_WINDOW1'))
pm_ops = re.search(r'^static const struct dev_pm_ops bcm4377_ops = \{.*?^\};', s, re.M | re.S).group()
# Suspend can unwind through the retained resume path.
resume_decls = ('static int bcm4377_resume_common(struct device *dev, bool thaw, bool cold);\n'
                'static int bcm4377_thaw(struct device *dev);\n'
                'static int bcm4377_resume(struct device *dev);\n')
fixture=fixture.replace('struct bcm4377_hw *hw;', 'const struct bcm4377_hw *hw;')
table_callbacks='''
static int send_cal(struct bcm4377_data *);
static int send_ptb(struct bcm4377_data *,const struct firmware *);
#define bcm4378_send_calibration send_cal
#define bcm4387_send_calibration send_cal
#define bcm4388_send_calibration send_cal
#define bcm4377_send_ptb send_ptb
#define bcm4378_send_ptb send_ptb
'''
code = (rom_macros + '\n' + fixture + hw_enum + hibernation_state + hw_macros
        + table_callbacks + hw_table + resume_decls + '\n'.join(bodies.values()) + pm_ops + '\n'
        + '\n'.join(core_bodies.values())
        + (r / 'tools/asahi/bcm4377-resume/controls.c').read_text())
(o/'production.c').write_text(code);env=dict(os.environ,TMPDIR=str(o/'tmp'))
c = subprocess.run(
    ['cc', '-I', str(r / 'tools/include'), '-std=gnu11', '-pthread', '-Wall', '-Wextra',
     '-Wno-unused-function', '-Wno-unused-parameter', '-fsanitize=address,undefined',
     '-fno-pie', '-no-pie', str(o / 'production.c'), '-o', str(o / 'controls')],
    env=env, capture_output=True, text=True)
(o/'compile.log').write_text(c.stdout+c.stderr);assert not c.returncode,c.stderr
def no_core():resource.setrlimit(resource.RLIMIT_CORE,(0,0))
results=[]
if a.mutation:
    cases = (cases,) if isinstance(cases, int) else cases
else:
    cases = (0, 1, 2, 28) if a.old_ref else range(157)
for n in cases:
 c=subprocess.run([str(o/'controls'),str(n)],capture_output=True,text=True,preexec_fn=no_core,env=dict(env,ASAN_OPTIONS='detect_leaks=1'))
 results.append({'case':n,'exit':c.returncode,'stdout':c.stdout,'stderr':c.stderr})
expected=-6 if a.old_ref or a.mutation else 0
receipt={'source_sha256':hashlib.sha256(s.encode()).hexdigest(),'core_sha256':hashlib.sha256(core.encode()).hexdigest(),'core_hci_sha256':hashlib.sha256(core_hci.encode()).hexdigest(),'core_bodies':{n:hashlib.sha256(v.encode()).hexdigest() for n,v in core_bodies.items()},'actual_hw_struct_sha256':hashlib.sha256(hw_struct.encode()).hexdigest(),'actual_hw_table_sha256':hashlib.sha256(hw_table.encode()).hexdigest(),'table_callback_fixture':'Production variant table compiled unchanged; only calibration/PTB callback names map to controlled send boundaries.', 'extracted_bodies':{n:hashlib.sha256(v.encode()).hexdigest() for n,v in bodies.items()},'shared_new_prerequisites_for_old':shared,'old_ref':a.old_ref,'mutation':a.mutation,'core_fixture_adapter':'Only HCI_UP test_bit index is translated from fixture mask32 to index5; production conditions/order unchanged.', 'source_semantics':'Actual driver callbacks and synchronous close/open helper; core request serialization, PCI/firmware and HCI services are controlled fixtures, not whole-kernel or radio execution.','translation_sha256':hashlib.sha256(code.encode()).hexdigest(),'controls':results,'expected_exit':expected}
(o/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n');assert all(x['exit']==expected for x in results),results
print(f'{len(results)} production controls passed')
