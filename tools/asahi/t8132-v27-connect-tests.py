#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Replay a firmware-27.2 T8132 dcpext's deferred tunnel connect and its release.

The production bodies of the Type-C reconnect work, the DPTX connect, its
session and admission checks, the wait for an earlier release's late answers,
the Type-C detach and the display release are compiled against host mocks of
the DPTX calls, the firmware's link configuration, the Thunderbolt binding and
the AFK transport. The replay drives a dock's tunnel on the Air (J713) on
firmware 27.2:

- the tunnel's provider revokes its binding before the work starts, between
  two DPTX calls, right after the connect's own admission check, and during
  the link wait: no DPTX call goes out for a revoked binding, as each is
  queued under the provider's admission (dcp_dptx_send_gated()), HPD is
  never raised for it, the connect does not report success for it, and the
  detach does not wait out the link wait;
- the CRTC is turned off (DPMS) before the work starts, between two calls and
  during the link wait: the connect never raises HPD on a CRTC turned off;
- a T8132 dcpext connects once per tunnel: a failed connect is not tried
  again blindly;
- a release the firmware does not answer for a display whose tunnel is gone
  gives the route back, and the DPTX port is held until the firmware answers
  that release, as its ticket tells (dcp_t8132_settle_locked()): a connect
  meanwhile does not use it, and does not wait for it either. The answer
  frees the port and connects the display attached meanwhile, whenever it
  comes (dcp_t8132_port_work()), also one that came before the hold was
  taken; an answer that refuses the release leaves it owed, and the next
  connect sends it before any connect call, as often as the dock asks, until
  one goes through; another call's answer, an older release's, or a run of
  the work alone keeps the port held; a release never answered keeps it held.
  The link calls the firmware makes for the old release are not acted on
  until the work has taken the answer. An HPD low unanswered goes on to the
  release, whose answer alone decides. A release not sent (-ENOSPC),
  refused, or timed out on a live link, or on a link without a tunnel (a
  fixed HDMI output), fails as before;
- a connect that fails once its display is requested releases it as a detach
  does (dcp_dptx_release_locked()): a release that times out holds the port,
  on a revoked or a live link, and a release refused is owed to the next
  release or connect. Only the firmware's answer frees a held port: no
  connect clears it;
- a release owed and sent again that times out holds the port as the first
  did, also with the replacement tunnel bound: whichever comes first, the
  dock's repeated request or the answer, only one release is ever
  outstanding, nothing is connected until it is answered, and an answer that
  carries it out connects the display with no release sent again; one that
  refuses it has it sent once more, also when the refusal settles before
  the release call returns (port free, release still owed). A release
  refused at once by the detach, sent again by the fabric and unanswered,
  holds as well;
- on another processor, a failed connect whose release the firmware does not
  answer is tried again past the usual budget, for a bounded time: it
  connects once the firmware answers, 15 s after the release at the latest,
  however many tries failed before that release. Commands left unanswered
  never take the port's last slots, whoever connects: a connect refused for
  them is left to the reconnect work. A validate or connect call left
  unanswered gives the same time, once per attachment, so a replacement tunnel
  attached while the firmware is still busy with the one before connects too,
  and so does a tiled display's second half. The detach, the end of the firmware
  session, a display connected and the end of that time leave later connects
  their usual budget; a connect made after that time starts it anew;
- the DPTX service's publication, or the tunnel's repeated request, connects
  a display attached while its connect could not run;
- the display processor's component unbinds with a release unanswered: its
  answer, the service's publication and a repeated request queue no work
  until the next bind, which takes the answer kept in the ticket;
- on the M4 backend's compact transport, the production afk_send_compact()
  commits a call with its first fragment under the provider's admission:
  revoked right after the connect's own check, or while a call waits for
  ring space (outside the admission), nothing goes out for the revoked
  binding and no message is left half sent;
- a display connected without a tunnel has DCP's report of it waited for once
  its link is up, also when an earlier connect lit the port already, but not
  when the link never comes; and it is attached anew when the Type-C work
  starts while DCP reports no display (dcp_typec_await_report_locked());
- the M4 backend (26.6.2) still waits for its unanswered compact calls,
  until a revocation or the CRTC's power-off, which wakes the wait.

Each mutation puts one piece back as it was, or drops it; the replay must then
fail.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DCP = (ROOT / 'drivers/gpu/drm/apple/dcp.c').read_text()
INTERNAL = (ROOT / 'drivers/gpu/drm/apple/dcp-internal.h').read_text()
FABRIC = ((ROOT / 'drivers/gpu/drm/apple/dcp-fabric.c').read_text() + '\n' +
          (ROOT / 'drivers/gpu/drm/apple/dcp-fabric-tunnel.c').read_text())
EFFECTS = (ROOT / 'drivers/gpu/drm/apple/dcp-fabric-effects.h').read_text()
SESSION = (ROOT / 'drivers/gpu/drm/apple/dcp-fabric-session.h').read_text()
TICKET = re.sub(r'^#include.*\n', '', (ROOT / 'drivers/gpu/drm/apple/afk-ticket.h').read_text(), flags=re.M)
AFK = (ROOT / 'drivers/gpu/drm/apple/afk-compact.c').read_text()
AFK_H = (ROOT / 'drivers/gpu/drm/apple/afk.h').read_text()
SOURCES = {'dcp': DCP, 'internal': INTERNAL, 'fabric': FABRIC, 'session': SESSION, 'effects': EFFECTS,
           'afk': AFK}
FUNCTIONS = [
    ('internal', 'dcp_is_v27_external'),
    ('session', 'dcp_fabric_session_valid'), ('effects', 'dcp_fabric_unplug_pending'),
    ('fabric', 'dcp_t8132_ext_m4_node'), ('fabric', 'dcp_is_t8132_ext'),
    ('fabric', 'dcp_t8132_ext_hw'), ('fabric', 'dcp_t8132_late_release'),
    ('fabric', 'dcp_t8132_link_report_late'),
    ('dcp', 'dcp_session_locked'), ('dcp', 'dcp_session_valid_locked'),
    ('dcp', 'dcp_connect_session_valid_locked'), ('dcp', 'dcp_connect_session_valid'),
    ('dcp', 'dcp_typec_sessionless'), ('dcp', 'dcp_queue_typec_reconnect_locked'),
    ('dcp', 'dcp_queue_typec_reconnect'), ('dcp', 'dcp_typec_answer_late_locked'),
    ('dcp', 'dcp_typec_answer_late_end'),
    ('dcp', 'dcp_t8132_wait_teardown_answers'),
    ('dcp', 'dcp_t8132_fw27'), ('dcp', 'dcp_t8132_port_held_locked'),
    ('dcp', 'dcp_t8132_settle_locked'), ('dcp', 'dcp_tb_tunnel_withdrawn'), ('dcp', 'dcp_connect_admitted_locked'),
    ('dcp', 'dcp_connect_admitted'), ('dcp', 'dcp_dptx_gate_open'),
    ('dcp', 'dcp_dptx_gate_arm'), ('dcp', 'dcp_dptx_gate_disarm'),
    ('dcp', 'dcp_dptx_gate_close'), ('dcp', 'dcp_dptx_send_gated'),
    ('dcp', 'dcp_watches_tunnel_withdrawal'), ('dcp', 'dcp_dptx_wait_linkcfg'),
    ('dcp', 'dcp_assert_hpd_before_link_wait'),
    ('dcp', 'dcp_dptx_connect_raw'), ('dcp', 'dcp_dptx_connect_report'),
    ('dcp', 'dcp_dptx_connect'), ('dcp', 'dcp_dptx_connect_attached'),
    ('dcp', 'dcp_typec_reconnect_work'),
    ('dcp', 'dcp_typec_attach_locked'), ('dcp', 'dcp_typec_attach_deferred'),
    ('dcp', 'dcp_t8132_tunnel_gone'), ('dcp', 'dcp_dptx_release_locked'),
    ('dcp', 'dcp_dptx_disconnect'), ('dcp', 'dcp_dptx_drop_oob'),
    ('dcp', 'dcp_dptx_disconnect_oob'), ('dcp', 'dcp_dptx_unplug_oob'),
    ('dcp', 'dcp_typec_crtc_turned_off'), ('dcp', 'dcp_typec_resume_locked'),
    ('dcp', 'dcp_t8132_port_work'),
    ('dcp', 'dcp_typec_attach_repeated'), ('dcp', 'dcp_sink_metadata'),
    ('dcp', 'dcp_disable_typec_work'), ('dcp', 'dcp_enable_typec_work'),
    ('afk', 'afk_compact_fragment_enqueue'), ('afk', 'afk_send_compact'),
]

# name -> (source, old, new)
MUTATIONS = {
    'lose-pending-on-logical-drop': ('effects', 'return unplugged ? ret != 0 : pending && ret;',
                                     'return unplugged && ret;'),
    'deferred-probe-not-cancelled': (
        'dcp', '\t\tdcp_typec_cancel_dropped_probe_locked(dcp);\n'
        '\t\tdcp_relink_attach(&dcp->relink, dcp->typec_generation);\n\t}\n\t/*\n'
        '\t * The session started here',
        '\t\tdcp_relink_attach(&dcp->relink, dcp->typec_generation);\n\t}\n\t/*\n'
        '\t * The session started here',
    ),
    # The HDMI reclaim work runs on after the Type-C work is disabled (unbind, suspend).
    'reclaim-not-disabled': ('dcp', '\tdisable_work_sync(&dcp->hdmi_reclaim_wq);\n', ''),
    # The connect checks the session alone, not the provider's admission.
    'no-admission': ('dcp', 'return !session || !session->cookie || !dcp_tb_tunnel_withdrawn(dcp, 0);',
                     'return true;'),
    # The calls go out after a check, not under the provider's admission.
    'no-gate': ('dcp', '\tif (ep != dcp->dptxep || READ_ONCE(dcp->dptx_gate_task) != current)\n\t\treturn enqueue(arg);',
                '\treturn enqueue(arg);'),
    # The connect reports success for a binding revoked during the link wait.
    'no-recheck-after-wait': ('dcp', '\tif (!dcp_connect_admitted(dcp, session, cable, recovery))\n\t\treturn -ESTALE;\n\tif (dcp->external) {',
                              '\tif (!dcp_connect_session_valid(dcp, session, cable, recovery))\n\t\treturn -ESTALE;\n\tif (dcp->external) {'),
    # The detach leaves the link wait to run out.
    'detach-no-link-wake': ('dcp', '\t\tif (dcp->dptx_tunnel || !dcp_typec_sessionless(dcp))\n'
                            '\t\t\tcomplete(&dcp->dptxport[0].linkcfg_completion);\n',
                            ''),
    # The detach ends the link wait of a tunnel only.
    'detach-no-altmode-link-wake': ('dcp', '\t\tif (dcp->dptx_tunnel || !dcp_typec_sessionless(dcp))\n',
                                    '\t\tif (dcp->dptx_tunnel)\n'),
    # A DP Alt Mode connect from the reconnect work keeps the short link wait.
    'altmode-short-link-wait': ('dcp', '\t\ttimeout = DPTX_ALTMODE_CONNECT_TIMEOUT;', '\t\ttimeout = DPTX_CONNECT_TIMEOUT;'),
    # The recovery of a dropped sink keeps the short link wait.
    'recovery-short-link-wait': ('dcp', ' ||\n\t\t  current_work() == &dcp->typec_dropped_wq.work)', ')'),
    # The deferred connect may wake a CRTC turned off.
    'deferred-wakes-off-crtc': ('dcp', '\t */\n\tdcp->typec_reconnect_recovery = true;\n\tdcp_queue_typec_reconnect_locked(dcp, 0);',
                                '\t */\n\tdcp_queue_typec_reconnect_locked(dcp, 0);'),
    # Blind retries of a failed firmware-27 connect.
    'blind-retries': ('dcp', '\tlimit = dcp_t8132_ext_hw(dcp) ?',
                      '\tlimit = dcp_is_t8132_ext(dcp) ?'),
    't6020-single-try': ('dcp', '\tlimit = dcp_t8132_ext_hw(dcp) ?',
                         '\tlimit = t6020 || dcp_t8132_ext_hw(dcp) ?'),
    't6020-wakes-off-crtc': ('dcp', '\t\trecovery = dcp->typec_reconnect_recovery || t6020;',
                             '\t\trecovery = dcp->typec_reconnect_recovery;'),
    't6020-retries-revoked': ('dcp', '\tif (!ret || (t6020 && ret == -ESTALE))', '\tif (!ret)'),
    # The usual budget while the firmware does not answer a release, as before.
    'late-release-short-budget': ('dcp', '\t\t    (limit > 1 && dcp->typec_late_answer.open &&',
                                  '\t\t    (false && dcp->typec_late_answer.open &&'),
    # Ten tries from the first failure instead of a time from the release.
    'late-release-counts-tries': ('dcp', '\t\t     time_before(started, dcp->typec_late_answer.until))) {',
                                  '\t\t     tries < 10)) {'),
    # A failed connect forgets that its release was not answered, as before.
    'late-release-forgotten': ('dcp', '\t\tif (err == -ETIMEDOUT && dcp->typec_generation == generation)\n'
                               '\t\t\tdcp_typec_answer_late_locked(dcp);\n', ''),
    # A connect whose attachment went meanwhile gives the next one the time.
    'late-release-wrong-attachment': ('dcp', '\t\tif (err == -ETIMEDOUT && dcp->typec_generation == generation)\n',
                                      '\t\tif (err == -ETIMEDOUT)\n'),
    # So does the release sent again for a display the detach did not get released.
    'late-rerelease-forgotten': ('dcp', '\t\tif (ret == -ETIMEDOUT)\n\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\tif (ret)\n',
                                 '\t\tif (ret)\n'),
    # An unanswered validate or connect call leaves the usual budget, as before.
    'late-validate-forgotten': ('dcp', '\t\t\tif (ret == -ETIMEDOUT)\n\t\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\t\tgoto out_unlock;\n',
                                '\t\t\tgoto out_unlock;\n'),
    'late-connect-forgotten': ('dcp', '\t\tif (ret == -ETIMEDOUT)\n\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\tgoto out_unlock;\n',
                               '\t\tgoto out_unlock;\n'),
    # Any failure of the validate or connect call gives the time, also one the firmware answered.
    'late-validate-any-error': ('dcp', '\t\t\tif (ret == -ETIMEDOUT)\n\t\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\t\tgoto out_unlock;\n',
                                '\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\t\tgoto out_unlock;\n'),
    'late-connect-any-error': ('dcp', '\t\tif (ret == -ETIMEDOUT)\n\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\tgoto out_unlock;\n',
                               '\t\tdcp_typec_answer_late_locked(dcp);\n\t\tgoto out_unlock;\n'),
    # Only the first port's unanswered calls give the time, as before.
    'late-answer-first-port': ('dcp', '\t\t\tif (ret == -ETIMEDOUT)\n\t\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\t\tgoto out_unlock;\n',
                               '\t\t\tif (ret == -ETIMEDOUT && !port)\n\t\t\t\tdcp_typec_answer_late_locked(dcp);\n\t\t\tgoto out_unlock;\n'),
    # Every unanswered release starts the time again: the tries never end.
    'late-release-extended': ('dcp', '\t     time_before(jiffies, dcp->typec_late_answer.until)))\n\t\treturn;\n',
                              '\t     time_before(jiffies, dcp->typec_late_answer.until)))\n\t\t(void)0;\n'),
    # A retry whose release goes unanswered past the end of the time starts it again.
    'late-release-extended-by-retry': ('dcp', '\t    (current_work() == &dcp->typec_reconnect_wq.work ||\n'
                                       '\t     time_before(jiffies, dcp->typec_late_answer.until)))\n',
                                       '\t    time_before(jiffies, dcp->typec_late_answer.until))\n'),
    # A time that ran out keeps a connect outside the work from starting its own.
    'late-release-expired-blocks': ('dcp', '\t    dcp->typec_late_answer.generation == dcp->typec_generation &&\n'
                                    '\t    (current_work() == &dcp->typec_reconnect_wq.work ||\n'
                                    '\t     time_before(jiffies, dcp->typec_late_answer.until)))\n',
                                    '\t    dcp->typec_late_answer.generation == dcp->typec_generation)\n'),
    # The tries take command slots without a limit.
    'slots-unlimited': ('dcp', '\t    afk_service_pending_cmds(dcp->dptxport[port].service) >= DPTX_RECONNECT_MAX_PENDING) {',
                        '\t    false) {'),
    # Only the reconnect work's own tries are held back, not a connect outside it.
    'slots-work-only': ('dcp', '\tif (dcp_is_typec_output(dcp) && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport',
                        '\tif (current_work() == &dcp->typec_reconnect_wq.work && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport'),
    # What the reconnect work does not retry is refused as well.
    'slots-held-fixed-output': ('dcp', '\tif (dcp_is_typec_output(dcp) && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport',
                                '\tif (!dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport'),
    'slots-unlimited-t6020': ('dcp', '\tif (dcp_is_typec_output(dcp) && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport',
                              '\tif (dcp_is_typec_output(dcp) && !dcp_uses_t6020_tunnel_flow(dcp) && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport'),
    'slots-held-t8132': ('dcp', '\tif (dcp_is_typec_output(dcp) && !dcp_t8132_ext_hw(dcp) &&\n\t    (!dcp->dptxport',
                         '\tif (dcp_is_typec_output(dcp) &&\n\t    (!dcp->dptxport'),
    # A refused connect is nobody's to try again, or wakes a CRTC turned off.
    'slots-refused-not-queued': ('dcp', '\t\t\tdcp_queue_typec_reconnect_locked(dcp, DPTX_RECONNECT_DELAY);\n\t\t}\n', '\t\t}\n'),
    'slots-refused-wakes-crtc': ('dcp', '\t\t\tif (recovery)\n\t\t\t\tdcp->typec_reconnect_recovery = true;\n', ''),
    # A refused retry starts a budget of its own: the tries never end.
    'slots-refused-retry-requeued': ('dcp', '\t\tif (current_work() != &dcp->typec_reconnect_wq.work) {\n\t\t\tif (recovery)',
                                     '\t\t{\n\t\t\tif (recovery)'),
    # A refused connect is reported as final to a caller that asks.
    'slots-refused-final': ('dcp', '\t\tret = -EBUSY;\n\t\tif (retryable)\n\t\t\t*retryable = true;\n', '\t\tret = -EBUSY;\n'),
    # Only the first port's slots are watched, not a tiled display's second.
    'slots-first-port': ('dcp', '\t    afk_service_pending_cmds(dcp->dptxport[port].service) >= DPTX_RECONNECT_MAX_PENDING) {',
                         '\t    !port && afk_service_pending_cmds(dcp->dptxport[port].service) >= DPTX_RECONNECT_MAX_PENDING) {'),
    # The gate refuses a display already connected.
    'slots-held-connected': ('dcp', '\t    (!dcp->dptxport[port].connected || dcp->dptxport[port].release_timed_out) &&\n', ''),
    # The next attachment inherits the time.
    'late-release-survives-detach': ('dcp', '\t\t     dcp->typec_late_answer.generation == dcp->typec_generation &&\n'
                                     '\t\t     dptx_service_available(&dcp->dptxport[0]) &&\n',
                                     '\t\t     dptx_service_available(&dcp->dptxport[0]) &&\n'),
    # A closed service is tried for as long as one that may answer.
    'late-release-survives-service': ('dcp', '\t\t     dptx_service_available(&dcp->dptxport[0]) &&\n\t\t     time_before(', '\t\t     time_before('),
    # A time that ran out unused keeps the next late release from starting its own.
    'late-release-never-expires': ('dcp', '\tif (time_after_eq(jiffies, dcp->typec_late_answer.until))\n'
                                   '\t\tdcp->typec_late_answer.open = false;\n', ''),
    # A display connected keeps the time for a later, unrelated failure.
    'late-release-survives-connect': ('dcp', '\tdcp_typec_answer_late_end(dcp, generation);\n', ''),
    # A connect whose display was released since ends a newer connect's time.
    'late-release-ended-by-stale-connect': ('dcp', '\t\tif (dcp->dptxport[port].connected ?\n\t\t    dcp->dptxport[port].release_timed_out : used)\n',
                                            '\t\tif (dcp->dptxport[port].release_timed_out || (port && used && !dcp->dptxport[port].connected))\n'),
    'late-release-ended-by-stale-release': ('dcp', '\t\t    dcp->dptxport[port].release_timed_out : used)\n',
                                            '\t\t    false : used)\n'),
    # Only the first port's unanswered release keeps the time, not a tiled display's second, as before.
    'late-release-ended-by-second-port': ('dcp', '\t\t    dcp->dptxport[port].release_timed_out : used)\n',
                                          '\t\t    !port && dcp->dptxport[port].release_timed_out : used)\n'),
    # The mark of a release whose session ended, its port no longer connected, keeps the time.
    'late-release-kept-by-old-mark': ('dcp', '\t\tif (dcp->dptxport[port].connected ?\n\t\t    dcp->dptxport[port].release_timed_out : used)\n',
                                      '\t\tif (dcp->dptxport[port].release_timed_out || (used && !dcp->dptxport[port].connected))\n'),
    # A connect of an earlier attachment ends the time of this one's.
    'late-release-ended-by-old-attachment': ('dcp', '\tif (dcp->typec_generation != generation)\n\t\treturn;\n\tfor (port', '\tfor (port'),
    # The first half of a tiled display ends the time the second needs.
    'late-release-ended-by-half': ('dcp', '\t\tbool used = !port || READ_ONCE(dcp->split.active);\n', '\t\tbool used = !port;\n'),
    # Any release error on firmware 27 taken as done, as before.
    'any-error-released': ('dcp', '} else if (ret == -ETIMEDOUT &&\n\t\t\t   ((ticket && owed) || dcp_t8132_tunnel_gone(dcp, port))) {',
                           '} else if (ret && dcp_t8132_ext_hw(dcp)) {'),
    # A release owed and sent again holds only while no tunnel is bound, as before.
    'owed-retry-unfenced': ('dcp', '\t\t\t   ((ticket && owed) || dcp_t8132_tunnel_gone(dcp, port))) {',
                            '\t\t\t   dcp_t8132_tunnel_gone(dcp, port)) {'),
    # An owed release answered with a late refusal before returning leaves release_owed set without stopping the connect.
    'owed-late-refusal-connects': ('dcp', '\t\tif (!ret && (dcp_t8132_port_held_locked(dcp) ||\n'
                                   '\t\t\t     dcp->dptxport[port].release_owed))\n',
                                   '\t\tif (!ret && dcp_t8132_port_held_locked(dcp))\n'),
    # A failed connect's release is owed only once it failed, as before.
    'failed-connect-not-owed': ('dcp', '\tdcp->dptxport[port].release_owed = true;\n\terr = dcp_dptx_release_locked(dcp, port);\n'
                                '\tif (err) {\n\t\tdev_warn(dcp->dev, "dcp_dptx_connect: port %u not released (%d): its release is owed\\n",\n'
                                '\t\t\t port, err);\n\t\tdcp->dptxport[port].connected = false;\n',
                                '\terr = dcp_dptx_release_locked(dcp, port);\n'
                                '\tif (err) {\n\t\tdev_warn(dcp->dev, "dcp_dptx_connect: port %u not released (%d): its release is owed\\n",\n'
                                '\t\t\t port, err);\n\t\tdcp->dptxport[port].connected = false;\n'
                                '\t\tdcp->dptxport[port].release_owed = true;\n'),
    # A live link's timed-out release taken as done.
    'live-link-released': ('dcp', '\treturn dcp_t8132_ext_hw(dcp) && !dcp_is_t8132_ext(dcp) && dcp->dptx_tunnel &&\n'
                           '\t       dcp_tb_tunnel_withdrawn(dcp, port);',
                           '\treturn dcp_t8132_ext_hw(dcp) && !dcp_is_t8132_ext(dcp);'),
    # The next connect reuses the port before the firmware answered.
    'no-fence': ('dcp', '\t} else if (dcp_t8132_port_held_locked(dcp)) {', '\t} else if (false) {'),
    # The M4 backend's wait is not ended by a revoked session.
    'fence-ignores-revocation': ('dcp', '\t\t\t   READ_ONCE(dcp->typec_generation) != generation ||\n', ''),
    # The hold is given up without the release's answer.
    'fence-gives-up': ('dcp', '\t    state == AFK_TICKET_SENT || state == AFK_TICKET_LATE)\n',
                       '\t    state == AFK_TICKET_SENT)\n'),
    # Any run of the work ends the hold, as with the endpoint-wide refusal count.
    'any-run-settles': ('dcp', '\tif (!dcp_t8132_port_held_locked(dcp) ||\n\t    state == AFK_TICKET_SENT || state == AFK_TICKET_LATE)\n\t\treturn;\n\tif (state == AFK_TICKET_DONE) {',
                        '\tif (!dcp_t8132_port_held_locked(dcp))\n\t\treturn;\n\tif (true) {'),
    # The release that takes the hold does not look whether the answer came already.
    'no-settle-at-release': ('dcp', '\t\t/* An answer may have come already. */\n\t\tdcp_t8132_settle_locked(dcp);\n', ''),
    # The firmware's link calls are acted on once a command slot is free, though the port is held.
    'filter-ends-with-slot': ('fabric', '\tif (!READ_ONCE(dcp->t8132_release_late))\n\t\treturn false;\n\tif (dcp_is_t8132_ext(dcp) &&',
                              '\tif (!READ_ONCE(dcp->t8132_release_late) || !late_pending)\n\t\treturn false;\n\tif (dcp_is_t8132_ext(dcp) &&'),
    # A connect clears the hold, as before (outside hpd_mutex, unanswered).
    'connect-clears-hold': ('dcp', '\tif (t8132 && dcp->dptxep && afk_compact_orphans_pending(dcp->dptxep)) {\n'
                            '\t\tret = dcp_t8132_wait_teardown_answers(',
                            '\tWRITE_ONCE(dcp->t8132_release_late, false);\n'
                            '\tif (t8132 && dcp->dptxep && afk_compact_orphans_pending(dcp->dptxep)) {\n'
                            '\t\tret = dcp_t8132_wait_teardown_answers('),
    # A failed connect releases its display ignoring the result, as before.
    'connect-release-ignored': ('dcp', '\tdcp->dptxport[port].release_owed = true;\n\terr = dcp_dptx_release_locked(dcp, port);\n',
                                '\tdptxport_release_display(dcp->dptxport[port].service);\n'
                                '\tdcp->dptxport[port].connected = false;\n\terr = 0;\n'),
    # A release not sent or refused is dropped instead of owed.
    'owed-dropped': ('dcp', '\t    (dcp->dptxport[port].connected || dcp->dptxport[port].release_owed)) {',
                     '\t    dcp->dptxport[port].connected) {'),
    # An answer that refused the release taken as the release done.
    'refusal-taken-as-release': ('dcp', '\t\tdcp->dptxport[0].release_owed = true;\n\t}\n\tWRITE_ONCE(dcp->t8132_release_late, false);',
                                 '\t}\n\tWRITE_ONCE(dcp->t8132_release_late, false);'),
    # The answer frees the port, but nothing connects the display attached meanwhile.
    'no-resume': ('dcp', '\tif (!dcp_t8132_port_held_locked(dcp))\n\t\tdcp_typec_resume_locked(dcp);\n}',
                  '}'),
    # The resume wakes a CRTC turned off.
    'resume-wakes-off-crtc': ('dcp', '\t    !dcp->typec_cable_connected || READ_ONCE(dcp->typec_crtc_off) ||',
                              '\t    !dcp->typec_cable_connected ||'),
    # Neither the service's publication nor a repeated request resumes a display.
    'repeat-no-resume': ('dcp', '\tif (dcp_t8132_fw27(dcp))\n\t\tschedule_work(&dcp->t8132_port_work);', '\t;'),
    # The work only cancelled at unbind: a late answer queues it again.
    'port-work-cancel-only': ('dcp', '\tdisable_work_sync(&dcp->t8132_port_work);', '\tcancel_work_sync(&dcp->t8132_port_work);'),
    # An answer that came while the work was off is never taken.
    'enable-drops-answer': ('dcp', '\t/* A release answered while the work was off frees its port now. */\n\tdcp_typec_attach_repeated(dcp);\n', ''),
    # A compact call goes out without the provider's admission, as before.
    'compact-ungated': ('afk', '\t\t\tret = dcp_dptx_send_gated(ep, afk_compact_fragment_enqueue, &first);',
                        '\t\t\tret = afk_compact_fragment_enqueue(&first);'),
    # The wait for ring space under the admission.
    'compact-waits-gated': ('afk', '\t\t\tret = dcp_dptx_send_gated(ep, afk_compact_fragment_enqueue, &first);',
                            '\t\t\tret = dcp_dptx_send_gated(ep, afk_compact_fragment_enqueue_waiting, &first);'),
    # DPMS does not wake the M4 backend's wait.
    'dpms-no-wake': ('dcp', '\tif (dcp->dptxep)\n\t\tafk_late_replies_wake(dcp->dptxep);\n}\n\n/*\n * Firmware 27: a T8132 dcpext\'s display attached',
                     '}\n\n/*\n * Firmware 27: a T8132 dcpext\'s display attached'),
    # The late link reports of the old release reach the new connect.
    'late-reports-acted-on': ('fabric', '\treturn dcp_t8132_ext_hw(dcp) && dcp_t8132_late_release(dcp, what);',
                              '\treturn false;'),
    # A timed-out release sets release_timed_out even when a ticket or release_owed follows it.
    'timed-out-release-ignores-ticket': ('dcp',
                                         '\t\tdcp->dptxport[port].release_timed_out =\n'
                                         '\t\t\tret == -ETIMEDOUT && !ticket && !owed;',
                                         '\t\tdcp->dptxport[port].release_timed_out = ret == -ETIMEDOUT;'),
    # A timed-out release sets release_timed_out even when release_owed already follows it.
    'timed-out-release-ignores-owed': ('dcp',
                                       '\t\tdcp->dptxport[port].release_timed_out =\n'
                                       '\t\t\tret == -ETIMEDOUT && !ticket && !owed;',
                                       '\t\tdcp->dptxport[port].release_timed_out =\n'
                                       '\t\t\tret == -ETIMEDOUT && !ticket;'),
    # A connect with release_owed set runs the release_timed_out path too and sends a second release.
    'timed-out-release-ignores-owed-connect': ('dcp',
                                               '\t\tif (!dcp->dptxport[port].release_timed_out ||\n'
                                               '\t\t    dcp->dptxport[port].release_owed) {\n',
                                               '\t\tif (!dcp->dptxport[port].release_timed_out) {\n'),
    # DCP's report of a display is not waited for, though its link came up.
    'link-up-report-not-awaited': ('dcp', '\t\t\t\tdcp_relink_link_up(&dcp->relink, generation, jiffies);\n'
                                   '\t\t\t\tdcp_typec_await_report_locked(dcp);\n',
                                   '\t\t\t\tdcp_relink_link_up(&dcp->relink, generation, jiffies);\n'),
    # Nor when the port is lit already.
    'lit-port-report-not-awaited': ('dcp', '\t\t\t\tscoped_guard(spinlock_irqsave, &dcp->relink_lock)\n'
                                    '\t\t\t\t\tdcp_typec_await_report_locked(dcp);\n', '\t\t\t\t;\n'),
    # The Type-C work starts without an attachment: neither place waits for its report then.
    'enable-not-attached': ('dcp', '\t\t\t\tif (!(READ_ONCE(dcp->typec_fw_state) & DCP_TYPEC_FW_CONNECTED))\n'
                            '\t\t\t\t\tdcp_relink_attach(&dcp->relink, dcp->typec_generation);\n', '\t\t\t\t;\n'),
    # It is attached only while DCP reported nothing since boot, not after a sleep in a recovery.
    'enable-attached-at-boot-only': ('dcp', 'if (!(READ_ONCE(dcp->typec_fw_state) & DCP_TYPEC_FW_CONNECTED))',
                                     'if (!READ_ONCE(dcp->typec_fw_state))'),
    # It is attached anew though DCP reports it.
    'enable-attached-though-reported': ('dcp', 'if (!(READ_ONCE(dcp->typec_fw_state) & DCP_TYPEC_FW_CONNECTED))',
                                        'if (true)'),
}
# No place waits for the report: all of the above at once.
MUTATIONS['report-never-awaited'] = [MUTATIONS[name] for name in (
    'link-up-report-not-awaited', 'lit-port-report-not-awaited', 'enable-not-attached')]


def function(text, name):
    match = re.search(r'^(?:VISIBLE_IF_KUNIT\s+)?(?:static\s+)?(?:inline\s+)?'
                      r'(?:bool|int|void|unsigned long|u64|struct dcp_fabric_session)\s+' + re.escape(name) +
                      r'\([^;{]*?\)\n\{', text, re.M | re.S)
    assert match, name
    pos = text.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (text[pos] == '{') - (text[pos] == '}')
        pos += 1
    return re.sub(r'^VISIBLE_IF_KUNIT\s+', '', text[match.start():pos]) + '\n'


def define(text, name):
    match = re.search(r'^#define ' + re.escape(name) + r'\b.*\n', text, re.M)
    assert match, name
    return match.group(0)


PRE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;
typedef uint16_t u16;
/* AFK_TICKET */
#define READ_ONCE(x) (x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_store_release(p, v) (*(p) = (v))
#define KUNIT_STATIC_STUB_REDIRECT(...) ((void)0)
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
static unsigned int infos, warns, errs;
#define dev_info(dev, ...) ((void)(dev), infos++)
#define dev_warn(dev, ...) ((void)(dev), warns++)
#define dev_err(dev, ...) ((void)(dev), errs++)
#define dev_dbg(dev, ...) ((void)(dev))
#define jiffies_to_msecs(j) ((unsigned int)(j))
static unsigned long jiffies;
static unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define time_before(a, b) ((long)((a) - (b)) < 0)
/* What another thread does while this one sleeps. */
static void (*at_sleep)(void);
/* Inside the provider's admission of a binding (apple_dp_tunnel_binding_call()). */
static bool in_admission;
static void usleep_range(unsigned long a, unsigned long b)
{
	(void)a; (void)b;
	/* A wait never holds the provider's lock. */
	assert(!in_admission);
	if (at_sleep) {
		void (*hook)(void) = at_sleep;

		at_sleep = NULL;
		hook();
	}
}
struct task_struct { int unused; };
static struct task_struct the_task;
#define current (&the_task)

/* Locks: held counts, checked where production asserts them. */
struct mutex { int held; };
/* What another thread waiting for a mutex does once it is released. */
static struct mutex *waited_lock;
static void (*waiter)(void);
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m)
{
	assert(m->held);
	m->held = 0;
	if (m == waited_lock && waiter) {
		void (*w)(void) = waiter;

		waiter = NULL;
		w();
	}
}
typedef struct mutex *mutex_ref;
static void mutex_ref_release(mutex_ref *m) { mutex_unlock(*m); }
static mutex_ref mutex_ref_take(struct mutex *m) { mutex_lock(m); return m; }
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define guard(kind) mutex_ref __attribute__((cleanup(mutex_ref_release))) CAT(guard_, __COUNTER__) = mutex_ref_take
#define scoped_guard(kind, lock) \
	for (bool CAT(once_, __LINE__) = true; CAT(once_, __LINE__);) \
		for (mutex_ref CAT(sg_, __LINE__) __attribute__((cleanup(mutex_ref_release))) = \
		     scoped_take_##kind(lock); CAT(once_, __LINE__); CAT(once_, __LINE__) = false)
#define scoped_take_mutex(lock) mutex_ref_take(lock)
static struct mutex spin_dummy;
#define scoped_take_spinlock_irqsave(lock) ((void)(lock), mutex_ref_take(&spin_dummy))
#define lockdep_assert_held(l) assert((l)->held)

struct completion { int done; };
static void reinit_completion(struct completion *c) { c->done = 0; }
static void complete(struct completion *c) { c->done++; }
/* Events at a wait, as another thread would make them meanwhile. */
static void (*at_link_wait)(void);
static void (*at_fence_wait)(void);
static unsigned int link_waits;
static unsigned long link_wait_spent;
static unsigned long wait_for_completion_timeout(struct completion *c, unsigned long timeout)
{
	link_waits++;
	if (at_link_wait) {
		void (*hook)(void) = at_link_wait;

		at_link_wait = NULL;
		hook();
	}
	if (c->done) {
		c->done--;
		return timeout;
	}
	jiffies += timeout;
	link_wait_spent += timeout;
	return 0;
}
static unsigned long fence_wait_spent;
/* Wakes of the late-answer waiters (afk_late_replies_wake(), an answer). */
static unsigned int late_wakes;
/* A wait sees a change only if it is woken for it, or at its end. */
#define wait_event_timeout(wq, cond, timeout) ({ \
	unsigned long __t = (timeout); \
	unsigned int __w = late_wakes; \
	(void)(wq); \
	(cond) ? 1 : ({ \
		if (at_fence_wait) { void (*h)(void) = at_fence_wait; at_fence_wait = NULL; h(); } \
		(late_wakes != __w && (cond)) ? 1 : \
		(jiffies += __t, fence_wait_spent += __t, (cond) ? 1 : 0); }); })

/* Works: queued, and disabled (disable_work_sync() blocks queueing until enable_work()). */
struct work_struct { int queued; int disabled; };
static bool schedule_work(struct work_struct *w)
{
	if (w->disabled)
		return false;
	w->queued++;
	return true;
}
static void disable_work_sync(struct work_struct *w) { w->disabled++; w->queued = 0; }
static void enable_work(struct work_struct *w) { assert(w->disabled); w->disabled--; }
static void cancel_work_sync(struct work_struct *w) { w->queued = 0; }
struct delayed_work { struct work_struct work; bool pending; unsigned int queued; unsigned long delay; };
static void disable_delayed_work_sync(struct delayed_work *w) { disable_work_sync(&w->work); w->pending = false; }
static void enable_delayed_work(struct delayed_work *w) { enable_work(&w->work); }
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
static void *system_freezable_wq;
static bool delayed_work_pending(struct delayed_work *w) { return w->pending; }
/* The work this thread runs, as the workqueue tracks it. */
static struct work_struct *running_work;
static struct work_struct *current_work(void) { return running_work; }
static bool mod_delayed_work(void *wq, struct delayed_work *w, unsigned long delay)
{
	(void)wq; w->pending = true; w->queued++; w->delay = delay; return false;
}
static bool cancel_delayed_work(struct delayed_work *w) { bool was = w->pending; w->pending = false; return was; }
static bool cancel_delayed_work_sync(struct delayed_work *w) { return cancel_delayed_work(w); }

/* Display */
enum { DPTX_ENDPOINT, DPTX_ENDPOINT_V2 };
enum { DCP_FIRMWARE_V_26_6 = 26, DCP_FIRMWARE_V_27_0 = 27, DCP_FIRMWARE_H17P = 17,
       DCP_FIRMWARE_V_26_6_DESKTOP = 260, DCP_FIRMWARE_V_12_3 = 12, DCP_FIRMWARE_V_13_5 = 13 };
enum { DRM_MODE_CONNECTOR_DisplayPort = 10, DRM_MODE_CONNECTOR_HDMIA = 11, DRM_MODE_CONNECTOR_USB = 32 };
struct device_node { const char *compatible; bool v27_2; };
struct device { struct device_node *of_node; };
struct platform_device { struct device dev; };
struct apple_dcp;
struct apple_dcp_afkep {
	int compact_orphan_wq; bool compact; struct apple_dcp *dcp;
	struct mutex tx_lock;
};
struct apple_epic_service { struct apple_dcp_afkep *ep; unsigned int pending; };
struct dcp_fabric_session { u64 generation; u64 cookie; };
struct dptx_port {
	struct apple_epic_service *service;
	bool connected, release_owed, release_timed_out, closed, tile_hint;
	u32 tunnel_drive_count;
	u32 link_rate, pending_link_rate;
	void *atcphy;
	struct completion linkcfg_completion;
};
struct apple_connector { struct platform_device *dcp; struct work_struct hotplug_wq; };
struct apple_dcp {
	struct device *dev;
	int fw_compat;
	struct { u32 num_dptx_ports; u8 dptx_endpoint; bool sink_metadata_edid, external_processor; } hw;
	struct mutex hpd_mutex, tb_lock, dptx_gate_lock, external_lock;
	struct task_struct *dptx_gate_task;
	u64 dptx_gate_cookie;
	void *phy, *avep, *relink_lock, *relink;
	struct { bool ext_pipe_off; } *desktop;
	struct apple_connector *connector;
	bool external, external_native, dptx_tunnel, typec_cable_connected, typec_crtc_off,
	     typec_follow_retiring, typec_work_enabled, crashed, t8132_release_late,
	     external_link_ready, external_error, placeholder_retried, main_display, rtkit_adopted,
	     ext_idle_paused;
	unsigned char missing_edid_retries;
	unsigned int typec_fw_state;
	bool desktop_external, ext272_pipe_off;
	struct dcp_ext272 *ext272;
	struct apple_dcp_typec_route *active_typec_route;
	int fixed_connector_type;
	void *hdmi_hpd;
	int connector_type, external_retries;
	struct delayed_work external_retry_wq;
	bool sleep_v27_torn;
	u64 typec_generation, tb_generation, typec_unplugs;
	u32 dptx_die, dptx_phy, dptx_dfp_port;
	unsigned int typec_reconnect_tries, typec_reconnect_generation;
	bool typec_reconnect_recovery, typec_unplug_pending;
	struct dcp_fabric_session typec_reconnect_session;
	struct { bool open; u64 generation; unsigned long until; } typec_late_answer;
	struct delayed_work typec_reconnect_wq, placeholder_edid_wq, typec_dropped_wq;
	struct afk_ticket t8132_release;
	struct work_struct t8132_port_work;
	/* What dcp_disable_typec_work() and dcp_enable_typec_work() also stop and start */
	struct { bool stopped; } announce;
	struct delayed_work typec_relink_wq, announce_wq, external_stop_retry_wq, hdmi_settle_wq,
			    hdmi_recheck_wq, link_recovery_wq, hotplug_retrain_retry_wq, hybrid_wq,
			    hdmi_converter_off_wq, peer_recall_wq;
	struct work_struct external_stop_work, tb_event_work;
	/* Takes a hybrid pipeline back for a fixed HDMI output (dcp_typec_hdmi_reclaim_work()) */
	struct work_struct hdmi_reclaim_wq;
	struct mutex tb_event_lock;
	unsigned int tb_events;
	void *tb_event_route;
	u64 tb_event_generation;
	struct completion typec_iomfb_hpd_ready;
	void *tb_dpin_ctx;
	struct { void *binding; bool active; } split;
	struct apple_dcp_afkep *dptxep;
	struct dptx_port dptxport[2];
};
static bool of_device_is_compatible(const struct device_node *n, const char *c)
{
	return n && !strcmp(n->compatible, c);
}
static bool apple_t8132_dcpext_v27_2(const struct device_node *n)
{
	return of_device_is_compatible(n, "apple,t8132-dcpext") && n->v27_2;
}
static bool of_machine_is_compatible(const char *c) { (void)c; return false; }
static struct platform_device *to_platform_device(struct device *d)
{
	return container_of(d, struct platform_device, dev);
}
static void *platform_get_drvdata(struct platform_device *p);
static int dcp_dptx_release_locked(struct apple_dcp *dcp, u32 port);
static inline int dcp_fabric_pmp_assert(struct apple_dcp *d, const char *why) { (void)d; (void)why; return 0; }
static inline void dcp_fabric_pmp_idle(struct apple_dcp *d) { (void)d; }
static inline void dcp_fabric_pmp_stop(struct apple_dcp *d, const char *why) { (void)d; (void)why; }
static inline void dcp_fabric_pmp_start(struct apple_dcp *d) { (void)d; }
static inline void dcp_boot_scanout_clear_unplugged(struct apple_dcp *d) { (void)d; }
static void dcp_peer_recall_resume(struct apple_dcp *d) { (void)d; }
static void dcp_typec_off_unplug_suspend(struct apple_dcp *d, bool cancel) { (void)d; (void)cancel; }
static void dcp_typec_off_unplug_resume(struct apple_dcp *d) { (void)d; }

/* The DPTX calls, in order, and the firmware behind them. */
static char rpcs[64][24];
static unsigned int nrpcs;
static int release_ret, set_hpd_low_ret, set_hpd_high_ret;
static bool hpd_high;
static void (*at_rpc)(const char *what);
/* Whether the firmware configures the link once HPD is raised. */
static bool link_comes;
static struct apple_dcp *the_dcp;
static void rpc(const char *what)
{
	assert(nrpcs < 64);
	snprintf(rpcs[nrpcs++], sizeof(rpcs[0]), "%s", what);
	if (at_rpc)
		at_rpc(what);
}
static unsigned int rpc_count(const char *what)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < nrpcs; i++)
		n += !strcmp(rpcs[i], what);
	return n;
}
static bool rpc_seen(const char *what)
{
	for (unsigned int i = 0; i < nrpcs; i++)
		if (!strcmp(rpcs[i], what))
			return true;
	return false;
}
/*
 * A DPTX call is queued through the V2 transport (afk_send_command_common()),
 * which hands its queueing to the gate (dcp_dptx_send_gated()); the reply
 * follows the queueing.
 */
int dcp_dptx_send_gated(struct apple_dcp_afkep *ep, int (*enqueue)(void *arg), void *arg);
static struct apple_dcp_afkep dptxep;
static int queue_rpc(void *what) { rpc(what); return 0; }
/*
 * Compact EPIC (the M4 backend): the production afk_send_compact() writes a
 * call's fragments to the ring (afk_send_compact_fragment(), mocked); the
 * first commits it. The ring is full for ring_full tries.
 */
#define AFK_COMPACT_FRAGMENT_SIZE 1028U
#define AFK_COMPACT_MESSAGE_MAX (1024U * 1024U)
#define FIELD_PREP(f, v) ((u64)(v) << 52)
#define RBEP_TYPE 0
#define RBEP_WAIT_FOR_SPACE 0x8
#define kvzalloc(n, f) calloc(1, n)
#define kvfree(p) free(p)
#define GFP_KERNEL 0
struct epic_compact_hdr { u8 seq, flags; u16 intf_id; u32 length; u64 timestamp; } __attribute__((packed));
struct epic_compact_sub_hdr { u8 type, category, unk, flags; u32 reserved; } __attribute__((packed));
static bool compact_mode;
static unsigned int ring_full, fragments, space_waits, desyncs;
static int afk_send_compact_fragment(struct apple_dcp_afkep *ep, u16 intf_id, const void *body,
				     size_t size, u32 total, bool allow_closed)
{
	(void)ep; (void)intf_id; (void)total; (void)allow_closed;
	if (ring_full) {
		ring_full--;
		return -EAGAIN;
	}
	/* The first fragment carries the call: the timestamp, the sub-header, then the payload. */
	if (!fragments++)
		rpc((const char *)body + 8 + sizeof(struct epic_compact_sub_hdr));
	(void)size;
	return 0;
}
static int afk_send_ret(struct apple_dcp_afkep *ep, u64 message) { (void)ep; (void)message; space_waits++; return 0; }
static void afk_compact_tx_desync(struct apple_dcp_afkep *ep, int ret) { (void)ep; (void)ret; desyncs++; }
static int afk_send_compact(struct apple_dcp_afkep *ep, u16 intf_id, u8 type, u8 category,
			    const void *payload, size_t payload_size, size_t wire_size);
/* The mutation that waits for ring space inside the admission. */
static int afk_compact_fragment_enqueue(void *data);
static int afk_compact_fragment_enqueue_waiting(void *data)
{
	int ret;

	while ((ret = afk_compact_fragment_enqueue(data)) == -EAGAIN)
		usleep_range(500, 1000);
	return ret;
}
static int send(const char *what)
{
	unsigned int before = nrpcs;
	int ret;

	if (compact_mode) {
		fragments = 0;
		ret = afk_send_compact(&dptxep, 1, 0xc0, 1, what, strlen(what) + 1, strlen(what) + 1);
	} else {
		ret = dcp_dptx_send_gated(&dptxep, queue_rpc, (void *)what);
	}
	/* Refused by the gate: nothing went out. */
	assert(!ret || nrpcs == before);
	return ret;
}
/*
 * Firmware silent until @answers_at (jiffies): a call waits 1 s for its answer
 * and then keeps its service's command slot until the firmware answers. With
 * @display_silent only requests and releases of a display go unanswered, with
 * @silent_service only that service's calls, with @silent_call only that call.
 */
static unsigned long answers_at;
static bool display_silent;
static struct apple_epic_service *silent_service;
static const char *silent_call;
static unsigned int most_pending;
static unsigned int afk_service_pending_cmds(struct apple_epic_service *s)
{
	if (time_after_eq(jiffies, answers_at))
		s->pending = 0;
	return s->pending;
}
static int fw_answer(struct apple_epic_service *s, const char *what)
{
	if (time_after_eq(jiffies, answers_at) || (silent_service && s != silent_service) ||
	    (display_silent && strcmp(what, "request") && strcmp(what, "release")) ||
	    (silent_call && strcmp(what, silent_call)))
		return 0;
	/* No slot left: the transport would refuse the call with -ENOSPC. */
	assert(s->pending < MAX_PENDING_CMDS);
	if (time_before(answers_at, jiffies + 1000)) {
		jiffies = answers_at;
		return 0;
	}
	jiffies += 1000;
	if (++s->pending > most_pending)
		most_pending = s->pending;
	return -ETIMEDOUT;
}
static int validate_ret, connect_ret;
static int dptxport_validate_connection(struct apple_epic_service *s, u8 a, u8 b, u8 c)
{ (void)a; (void)b; (void)c; return send("validate") ?: validate_ret ?: fw_answer(s, "validate"); }
static int dptxport_connect(struct apple_epic_service *s, u8 a, u8 b, u8 c, bool d)
{ (void)a; (void)b; (void)c; (void)d; return send("connect") ?: connect_ret ?: fw_answer(s, "connect"); }
static int dptxport_request_display(struct apple_epic_service *s)
{ return send("request") ?: fw_answer(s, "request"); }
static int dptxport_set_hpd(struct apple_epic_service *s, bool on)
{
	int ret;

	ret = send(on ? "hpd1" : "hpd0") ?: fw_answer(s, "hpd");
	if (ret)
		return ret;
	if (on && set_hpd_high_ret)
		return set_hpd_high_ret;
	if (!on && set_hpd_low_ret)
		return set_hpd_low_ret;
	hpd_high = on;
	if (on && link_comes) {
		complete(&the_dcp->dptxport[0].linkcfg_completion);
		complete(&the_dcp->dptxport[1].linkcfg_completion);
	}
	return 0;
}
static int dptxport_set_hpd_timeout(struct apple_epic_service *s, bool on, unsigned int ms)
{ (void)ms; return dptxport_set_hpd(s, on); }
/*
 * The transport behind a release followed by a ticket (afk_service_call_ticket()):
 * sending it numbers the ticket anew; a timeout keeps the call's slot for its
 * late answer, which records the outcome in the ticket if it still follows it.
 */
static bool late_pending;
static struct afk_ticket *late_ticket;
static u32 late_seq;
/* The late answer, come between the timeout and the call's return. */
static void (*at_release_timeout)(void);
static int dptxport_release_display_ticket(struct apple_epic_service *s, struct afk_ticket *t)
{
	int ret;

	/* Firmware 27: never a release while an earlier one is unanswered. */
	assert(!late_pending || the_dcp->fw_compat != DCP_FIRMWARE_V_27_0);
	ret = send("release");
	/* A release always goes out: it is never gated. */
	assert(!ret);
	if (fw_answer(s, "release")) {
		assert(!t);
		return -ETIMEDOUT;
	}
	if (t) {
		t->seq++;
		t->state = AFK_TICKET_SENT;
	}
	if (release_ret == -ETIMEDOUT) {
		late_pending = true;
		late_ticket = t;
		late_seq = t ? t->seq : 0;
		if (t)
			t->state = AFK_TICKET_LATE;
		if (at_release_timeout) {
			void (*hook)(void) = at_release_timeout;

			at_release_timeout = NULL;
			hook();
		}
	}
	return release_ret;
}
static int dptxport_release_display(struct apple_epic_service *s)
{
	return dptxport_release_display_ticket(s, NULL);
}
static bool dptx_service_available(struct dptx_port *p) { return p->service; }

/* The provider's binding, and its admission. */
static bool binding_live = true;
/* The provider revokes the binding right after the n-th check of it, under its own lock. */
static unsigned int revoke_after_checks;
/* The DPTX calls made when it did. */
static int revoked_at = -1;
static bool apple_dp_tunnel_binding_live(void *binding)
{
	bool live = binding_live;

	(void)binding;
	if (revoke_after_checks && !--revoke_after_checks) {
		binding_live = false;
		revoked_at = nrpcs;
	}
	return live;
}
static unsigned int gated_calls;
static int apple_dp_tunnel_binding_call(void *binding, int (*call)(void *arg), void *arg)
{
	int ret;

	(void)binding;
	if (!binding_live)
		return -ESTALE;
	gated_calls++;
	in_admission = true;
	ret = call(arg);
	in_admission = false;
	return ret;
}
#define symbol_get(sym) (&sym)
#define symbol_put(sym) ((void)0)

/* AFK: the M4 backend's compact orphans. */
static bool compact_orphans;
static unsigned int orphans_dropped;
static bool afk_compact_orphans_pending(struct apple_dcp_afkep *ep) { (void)ep; return compact_orphans; }
static unsigned int afk_compact_orphans_drop(struct apple_dcp_afkep *ep)
{ (void)ep; compact_orphans = false; return ++orphans_dropped; }
static void afk_late_replies_wake(struct apple_dcp_afkep *ep) { (void)ep; late_wakes++; }

/* The rest of the pipeline, as a firmware-27 dcpext of the DRM device has it. */
static bool fixed_output, t6020_flow;
static bool dcp_is_typec_output(struct apple_dcp *d) { (void)d; return !fixed_output; }
static bool dcp_is_usb4_output(struct apple_dcp *d) { return d->dptx_tunnel; }
static bool dcp_ext_dptx_607(struct apple_dcp *d) { (void)d; return false; }
static bool dcp_dp2hdmi_link_optional(struct apple_dcp *d) { (void)d; return false; }
static bool dcp_uses_t6020_tunnel_flow(struct apple_dcp *d) { (void)d; return t6020_flow; }
/* A Type-C output: dcp_assert_hpd_before_link_wait() never reads a fixed HDMI HPD here. */
static int gpiod_get_value_cansleep(void *gpio) { (void)gpio; assert(!"fixed HDMI HPD on a Type-C output"); return 0; }
static bool iomfb_v14_7_external_ready(struct apple_dcp *d) { (void)d; return true; }
static int iomfb_v14_7_external_open(struct apple_dcp *d) { (void)d; return 0; }
static bool dcpext_scanout_terminal(struct apple_dcp *d) { (void)d; return false; }
static void dcpext_scanout_link_restored(struct apple_dcp *d) { (void)d; }
static void dcpext_scanout_invalidate(struct apple_dcp *d) { (void)d; }
static int dcp_typec_phy_on(struct apple_dcp *d) { (void)d; return 0; }
static bool dcp_is_ext26(struct apple_dcp *d) { (void)d; return false; }
static int dcp_direct_crossbar_link(struct apple_dcp *d, bool up) { (void)d; (void)up; return 0; }
static bool dcp_is_retained_external(struct apple_dcp *d) { (void)d; return false; }
static bool dcp_hdmi_port_attached(struct apple_dcp *d) { (void)d; return false; }
static void av_service_connect(struct apple_dcp *d) { (void)d; }
static void av_service_disconnect(struct apple_dcp *d) { (void)d; }
static void dcp_relink_link_up(void *r, u64 g, unsigned long j) { (void)r; (void)g; (void)j; }
/* The attachments recorded, and the last one. */
static unsigned int relink_attaches;
static u64 relink_attached;
static void dcp_relink_attach(void *r, u64 g)
{
	(void)r;
	assert(spin_dummy.held);
	relink_attaches++;
	relink_attached = g;
}
/* The times DCP's report of a sink was waited for, and the DPTX calls made by then. */
static unsigned int report_waits;
static int report_wait_rpcs;
static void dcp_typec_await_report_locked(struct apple_dcp *d)
{
	assert(spin_dummy.held && d->hpd_mutex.held);
	assert(d->dptxport[0].connected);
	report_waits++;
	report_wait_rpcs = nrpcs;
}
static void dcp_firmware_metadata_connection(struct apple_dcp *d, u64 g, bool c) { (void)d; (void)g; (void)c; }
static void dcp_announce_kick(struct apple_dcp *d) { (void)d; }
static void dcp_180hz_notify(struct apple_dcp *d) { (void)d; }
static void dcp_hdr_metadata_replay(struct apple_dcp *d) { (void)d; }
static int dcp_ext_idle_wake(struct apple_dcp *d) { (void)d; return 0; }
static bool dcp_fabric_hdmi_converter_wake(struct apple_dcp *d) { (void)d; return false; }
static int dcp_desktop_dptx_connect(struct apple_dcp *d, u32 port) { (void)d; (void)port; abort(); }
static int dcp_external_link_locked(struct apple_dcp *d) { (void)d; abort(); }
/* A tiled display's second half, on port 1. */
static int dcp_dptx_connect(struct apple_dcp *d, u32 port);
static int dcp_dptx_connect_tile(struct apple_dcp *d) { return d->split.active ? dcp_dptx_connect(d, 1) : 0; }
static void dcp_t8132_dptx_teardown_log(struct apple_dcp *d, u32 port, const char *what, int ret)
{ (void)d; (void)port; (void)what; if (ret) warns++; }
static void dcp_t8132_hpd_low(struct apple_dcp *d, u32 port) { (void)d; (void)port; abort(); }
static void iomfb_m4_external_link_gone(struct apple_dcp *d) { (void)d; }
static void iomfb_m4_ext_relink_lost(struct apple_dcp *d) { (void)d; }
static int dcp_peer_unplug_v27(struct apple_dcp *d) { (void)d; return 0; }
static void disconnected_hpd_event(struct apple_connector *c) { (void)c; }
static void apple_connector_queue_release_crtc(struct apple_connector *c) { (void)c; }
static void dcp_typec_cancel_dropped_probe_locked(struct apple_dcp *d)
{
	assert(spin_dummy.held);
	d->typec_dropped_wq.pending = false;
}
static void dcp_typec_cancel_dropped_probe_sync(struct apple_dcp *d)
{
	cancel_delayed_work_sync(&d->typec_dropped_wq);
}
/* The detach keeps the watchdog of a present taken for the display that goes. */
static unsigned int presents_lost;
static bool iomfb_present_lost(struct apple_dcp *d, bool poweroff)
{
	assert(!d->typec_dropped_wq.pending);
	assert(!poweroff); presents_lost++; return false;
}
static int dcp_desktop_dptx_disconnect_oob(struct apple_dcp *d, u32 port) { (void)d; (void)port; abort(); }
static int dcp_external_disconnect(struct apple_dcp *d, bool oob) { (void)d; (void)oob; abort(); }
static void dcp_peer_release_26_6(struct apple_dcp *d) { (void)d; abort(); }
#define atomic_set(p, v) (*(p) = (v))
static void dpavservep_detach(struct apple_dcp *d) { (void)d; abort(); }
static void dcp_relink_enable(void *r, bool on) { (void)r; (void)on; }
static void dcp_hdmi_disable(struct apple_dcp *d) { (void)d; }
static void dcp_hdmi_enable(struct apple_dcp *d) { (void)d; }
static void dcp_announce_arm(struct apple_dcp *d) { (void)d; abort(); }
static bool dcp_announce_owed(void *a) { (void)a; abort(); }
'''

CASES = r'''
static struct platform_device pdev;
static struct apple_dcp *dcp = &((struct { struct apple_dcp d; }){ 0 }).d;
static void *platform_get_drvdata(struct platform_device *p) { (void)p; return the_dcp; }
static struct device_node j713_27 = { "apple,t8132-dcpext", true };
static struct device_node j713_26 = { "apple,t8132-dcpext", false };
/* A firmware-27 dcpext of another SoC. */
static struct device_node other_27 = { "apple,t6050-dcpext", true };
static struct apple_epic_service service = { .ep = &dptxep }, tile_service = { .ep = &dptxep };
static int binding;

/* A dcpext of J713 on firmware 27.2 (or the M4 backend), routed to a dock's tunnel */
static void setup(struct device_node *node)
{
	static struct apple_dcp d;

	memset(&d, 0, sizeof(d));
	pdev.dev.of_node = node;
	d.dev = &pdev.dev;
	d.fw_compat = node->v27_2 ? DCP_FIRMWARE_V_27_0 : DCP_FIRMWARE_V_26_6;
	d.hw.num_dptx_ports = 1;
	d.hw.dptx_endpoint = node == &other_27 ? DPTX_ENDPOINT_V2 : DPTX_ENDPOINT;
	d.phy = &d;
	d.dptx_tunnel = true;
	d.typec_work_enabled = true;
	d.connector_type = DRM_MODE_CONNECTOR_USB;
	d.tb_generation = 7;
	d.tb_dpin_ctx = &binding;
	d.dptxep = &dptxep;
	dptxep.dcp = &d;
	d.dptxport[0].service = &service;
	d.typec_generation = 40;
	the_dcp = dcp = &d;
	nrpcs = 0; warns = errs = infos = 0; link_waits = 0; link_wait_spent = fence_wait_spent = 0;
	release_ret = set_hpd_low_ret = 0; hpd_high = false; link_comes = true; binding_live = true;
	late_pending = compact_orphans = false; orphans_dropped = late_wakes = presents_lost = 0;
	late_ticket = NULL; late_seq = 0; at_release_timeout = NULL; set_hpd_high_ret = 0;
	at_rpc = NULL; at_link_wait = at_fence_wait = NULL; waiter = NULL;
	revoke_after_checks = gated_calls = 0;
	relink_attaches = report_waits = 0; relink_attached = 0; report_wait_rpcs = -1;
	revoked_at = -1;
	validate_ret = connect_ret = 0; silent_call = NULL;
	answers_at = jiffies; display_silent = fixed_output = t6020_flow = false; silent_service = NULL;
	service.pending = tile_service.pending = most_pending = 0;
	compact_mode = false; dptxep.compact = false; ring_full = fragments = space_waits = desyncs = 0;
	at_sleep = NULL;
}

/* The provider's tunnel goes: it revokes, then the fabric detaches (dcp_tb_release_locked()). */
static void revoke(void) { binding_live = false; }
static void detach(void)
{
	binding_live = false;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0);
}
/* The DPTX calls made before the CRTC was turned off. */
static unsigned int dpms_mark;
static bool hpd_raised_after_dpms(void)
{
	for (unsigned int i = dpms_mark; i < nrpcs; i++)
		if (!strcmp(rpcs[i], "hpd1"))
			return true;
	return false;
}
static void dpms_off(void)
{
	dpms_mark = nrpcs;
	/* dcp_poweroff(): the CRTC is off, then its own release. */
	dcp_typec_crtc_turned_off(dcp);
	cancel_delayed_work(&dcp->typec_reconnect_wq);
	if (dcp->dptxport[0].connected) {
		dptxport_set_hpd(dcp->dptxport[0].service, false);
		dcp_dptx_disconnect(dcp, 0);
	}
}

static void run_work(void)
{
	assert(!dcp->hpd_mutex.held && !dcp->tb_lock.held);
	/* It runs once the delay it was queued with is over. */
	if (dcp->typec_reconnect_wq.pending)
		jiffies += dcp->typec_reconnect_wq.delay;
	dcp->typec_reconnect_wq.pending = false;
	running_work = &dcp->typec_reconnect_wq.work;
	dcp_typec_reconnect_work(&dcp->typec_reconnect_wq.work);
	running_work = NULL;
	assert(!dcp->hpd_mutex.held && !dcp->tb_lock.held);
}

static const char *revoke_after;
static void revoke_at(const char *what) { if (!strcmp(what, revoke_after)) revoke(); }
/* DPMS during a DPTX call of the connect: it waits for hpd_mutex. */
static void dpms_at(const char *what)
{
	if (strcmp(what, revoke_after))
		return;
	waited_lock = &dcp->hpd_mutex;
	waiter = dpms_off;
}

static void connect_cases(void)
{
	/* The deferred connect of a tunnel: validate, connect, request, HPD, link. */
	setup(&j713_27);
	dcp_typec_attach_deferred(dcp);
	assert(dcp->typec_reconnect_wq.pending && dcp->typec_reconnect_recovery);
	run_work();
	assert(nrpcs == 4 && rpc_seen("validate") && rpc_seen("request") && hpd_high);
	assert(dcp->dptxport[0].connected && !warns);
	assert(!dcp->external_link_ready);
	/* Every call of the tunnel's connect went out under the provider's admission. */
	assert(gated_calls == 4 && !dcp->dptx_gate_task && !dcp->dptx_gate_lock.held);
	puts("ok connect: the deferred connect of a live tunnel lights it");

	/*
	 * Revoked right after a check of the connect said it was admitted,
	 * before the call it checked for: that call is refused by the gate.
	 */
	for (unsigned int i = 1; i <= 4; i++) {
		setup(&j713_27);
		dcp_typec_attach_deferred(dcp);
		revoke_after_checks = i;
		run_work();
		assert(nrpcs == (i == 4 ? 4 : i - 1) && !hpd_high && !rpc_seen("hpd1"));
		assert(!dcp->dptx_gate_task && !dcp->dptx_gate_lock.held);
		/* The display requested is released, which is never gated. */
		if (i == 4)
			assert(!strcmp(rpcs[3], "release"));
	}
	puts("ok connect: revoked right after its admission check: the call is refused");

	/* Revoked during the link wait, its link come: no success reported. */
	setup(&j713_27);
	dcp->typec_dropped_wq.pending = true;
	dcp_typec_attach_deferred(dcp);
	assert(!dcp->typec_dropped_wq.pending);
	at_link_wait = revoke;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, true, false, NULL) == -ESTALE);
	puts("ok connect: revoked during the link wait: not reported connected");

	/* Revoked before the work starts: no DPTX call at all. */
	setup(&j713_27);
	dcp_typec_attach_deferred(dcp);
	revoke();
	run_work();
	assert(nrpcs == 0 && !hpd_high && !dcp->dptxport[0].connected);
	assert(!dcp->typec_reconnect_wq.pending);
	puts("ok connect: revoked before the work: no DPTX call");

	/* Revoked between two calls: nothing after it, a display request withdrawn. */
	static const char *const steps[] = { "validate", "connect", "request" };
	for (unsigned int i = 0; i < 3; i++) {
		setup(&j713_27);
		dcp_typec_attach_deferred(dcp);
		revoke_after = steps[i]; at_rpc = revoke_at;
		run_work();
		assert(!rpc_seen("hpd1") && !hpd_high && !dcp->dptxport[0].connected);
		assert(nrpcs == i + 1 + (i == 2));
		if (i == 2)
			assert(!strcmp(rpcs[3], "release"));
	}
	puts("ok connect: revoked between DPTX calls: none after, HPD never raised");

	/* Revoked during the link wait: the detach ends the wait at once. */
	setup(&j713_27);
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	dcp->typec_dropped_wq.pending = true;
	at_link_wait = detach;
	run_work();
	assert(link_wait_spent == 0);
	assert(!dcp->dptxport[0].connected && rpc_seen("release"));
	assert(!dcp->typec_reconnect_wq.pending && presents_lost == 1);
	puts("ok connect: revoked during the link wait: the detach does not wait it out");

	/* DP Alt Mode: the work waits longer for the link, and the detach ends that wait too. */
	setup(&j713_27);
	dcp->dptx_tunnel = false;
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	run_work();
	assert(link_waits == 1 && link_wait_spent == DPTX_ALTMODE_CONNECT_TIMEOUT);
	assert(!dcp->dptxport[0].connected);
	setup(&j713_27);
	dcp->dptx_tunnel = false;
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	at_link_wait = detach;
	run_work();
	assert(link_wait_spent == 0);
	assert(!dcp->dptxport[0].connected && !dcp->typec_reconnect_wq.pending);
	puts("ok connect: DP Alt Mode: a longer link wait in the work, ended at once by the detach");

	/* So does the recovery of a dropped sink. Any other caller may hold the fabric lock. */
	for (unsigned int i = 0; i < 3; i++) {
		const unsigned long spent[] = { DPTX_ALTMODE_CONNECT_TIMEOUT, 0, DPTX_CONNECT_TIMEOUT };

		setup(&j713_27);
		dcp->dptx_tunnel = false;
		dcp->typec_cable_connected = true;
		scoped_guard(mutex, &dcp->hpd_mutex)
			dcp->typec_reconnect_session = dcp_session_locked(dcp);
		link_comes = false;
		at_link_wait = i == 1 ? detach : NULL;
		running_work = i < 2 ? &dcp->typec_dropped_wq.work : NULL;
		assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, true, false, NULL) != 0);
		running_work = NULL;
		assert(link_waits == 1 && link_wait_spent == spent[i]);
		assert(!dcp->dptxport[0].connected);
	}
	puts("ok connect: DP Alt Mode: the recovery of a dropped sink waits as long, other callers do not");

	/* DPMS off before the work starts, between calls, during the wait. */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	dpms_off();
	run_work();
	assert(nrpcs == 0 && !hpd_high);
	/*
	 * During a DPTX call: the power-off waits for hpd_mutex, which the
	 * connect holds from its first call to its HPD; it then lowers that HPD
	 * and releases the display, and the connect raises nothing after.
	 */
	for (unsigned int i = 0; i < 3; i++) {
		setup(&j713_27);
		dcp->typec_cable_connected = true;
		dcp_typec_attach_deferred(dcp);
		revoke_after = steps[i]; at_rpc = dpms_at;
		link_comes = false;
		run_work();
		assert(dpms_mark && !hpd_raised_after_dpms() && !hpd_high);
		assert(!strcmp(rpcs[nrpcs - 1], "release") && !dcp->dptxport[0].connected);
		assert(link_waits == 1 && !dcp->typec_reconnect_wq.pending);
	}
	setup(&j713_27);
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	at_link_wait = dpms_off;
	run_work();
	assert(!hpd_raised_after_dpms() && !hpd_high);
	assert(!strcmp(rpcs[nrpcs - 1], "release") && !dcp->dptxport[0].connected);
	assert(!dcp->typec_reconnect_wq.pending);
	puts("ok connect: a CRTC turned off is never woken by the deferred connect");

	/* A connect that fails is not tried again blindly. */
	setup(&j713_27);
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	run_work();
	assert(link_waits == 1 && !dcp->typec_reconnect_wq.pending);
	assert(dcp->typec_reconnect_wq.queued == 1);
	puts("ok connect: a failed firmware-27 connect is not retried blindly");
}

static int release(bool live, bool tunnel, int ret, struct device_node *node)
{
	int r;

	setup(node);
	dcp->typec_work_enabled = true;
	dcp->dptxport[0].connected = true;
	dcp->dptx_tunnel = tunnel;
	binding_live = live;
	release_ret = ret;
	scoped_guard(mutex, &dcp->hpd_mutex)
		r = dcp_dptx_release_locked(dcp, 0);
	assert(rpc_seen("release"));
	assert(!r == !dcp->dptxport[0].connected);
	return r;
}

static void release_cases(void)
{
	/* The tunnel went and the release timed out: route back, port held. */
	assert(release(false, true, -ETIMEDOUT, &j713_27) == 0 && dcp->t8132_release_late);
	/* Not sent, refused, or on a live or fixed link: the error, as before. */
	assert(release(false, true, -ENOSPC, &j713_27) == -ENOSPC && !dcp->t8132_release_late);
	assert(release(false, true, -EIO, &j713_27) == -EIO);
	assert(release(true, true, -ETIMEDOUT, &j713_27) == -ETIMEDOUT && !dcp->t8132_release_late);
	assert(release(true, false, -ETIMEDOUT, &j713_27) == -ETIMEDOUT);
	assert(release(false, true, 0, &j713_27) == 0 && !dcp->t8132_release_late);
	/* The M4 backend, as before: taken as released whatever the firmware says. */
	assert(release(true, true, -EIO, &j713_26) == 0);
	assert(release(true, true, -ETIMEDOUT, &j713_26) == 0 && dcp->t8132_release_late);
	puts("ok release: only a timed-out release of a gone tunnel is taken as done");

	/* Only a failed physical unplug leaves a release pending until a successful retry. */
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	set_hpd_low_ret = -EIO;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == -EIO && !dcp->typec_unplug_pending);
	assert(dcp_dptx_unplug_oob(&pdev, 0) == -EIO && dcp->typec_unplug_pending);
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == -EIO && dcp->typec_unplug_pending);
	set_hpd_low_ret = 0;
	assert(dcp_dptx_unplug_oob(&pdev, 0) == 0 && !dcp->typec_unplug_pending);

	/* An unanswered HPD low of a gone tunnel goes on to the release, whose answer holds. */
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	set_hpd_low_ret = -ETIMEDOUT; release_ret = -ETIMEDOUT;
	binding_live = false;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0);
	assert(rpc_seen("release") && dcp->t8132_release_late && !dcp->dptxport[0].connected);
	/*
	 * The HPD low unanswered, the release answered in time: the port is
	 * free, whenever the HPD low's answer comes and its work runs (before
	 * or after the release), and the dock's next tunnel connects.
	 */
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	set_hpd_low_ret = -ETIMEDOUT;
	binding_live = false;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0);
	assert(rpc_seen("release") && !dcp->t8132_release_late && !dcp->dptxport[0].connected);
	set_hpd_low_ret = 0;
	dcp->t8132_port_work.queued++;
	dcp_t8132_port_work(&dcp->t8132_port_work);
	binding_live = true;
	dcp->tb_generation++;
	dcp_typec_attach_deferred(dcp);
	nrpcs = 0;
	dcp->typec_reconnect_wq.pending = false;
	dcp_typec_reconnect_work(&dcp->typec_reconnect_wq.work);
	assert(hpd_high && dcp->dptxport[0].connected);
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	set_hpd_low_ret = -ETIMEDOUT;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == -ETIMEDOUT && !rpc_seen("release"));
	puts("ok release: an unanswered HPD low only of a gone tunnel goes on");
}

/*
 * The firmware answers the timed-out release (afk_recv_handle_reply()): its
 * ticket records the outcome if it still follows that call, its waiters are
 * woken and the work queued.
 */
static void answer_as(enum afk_ticket_state outcome)
{
	assert(late_pending);
	if (late_ticket && late_ticket->seq == late_seq)
		late_ticket->state = outcome;
	late_pending = false;
	late_ticket = NULL;
	late_wakes++;
	schedule_work(&dcp->t8132_port_work);
}
static void answer(void) { answer_as(AFK_TICKET_DONE); }
/* ... refusing it. */
static void answer_refused(void) { answer_as(AFK_TICKET_REFUSED); }
/* Another timed-out call's late answer: its own slot freed, the work queued. */
static void other_answer(void)
{
	late_wakes++;
	schedule_work(&dcp->t8132_port_work);
}
static void run_port_work(void)
{
	assert(dcp->t8132_port_work.queued);
	dcp->t8132_port_work.queued = 0;
	dcp_t8132_port_work(&dcp->t8132_port_work);
	assert(!dcp->hpd_mutex.held);
}

/* The dock's tunnel comes back: a new binding, on the same pipeline. */
static void replug(void)
{
	binding_live = true;
	dcp->tb_generation++;
	dcp_typec_attach_deferred(dcp);
}

/* The dock hands over a replacement request: detach, then the new tunnel. */
static void replace(void)
{
	detach();
	replug();
}

/* A gone tunnel's release unanswered, the dock back: its connect does not use the port. */
static void held_replug(void)
{
	release(false, true, -ETIMEDOUT, &j713_27);
	late_pending = true;
	dcp->typec_cable_connected = false;
	replug();
	nrpcs = 0;
	release_ret = 0;
	run_work();
	assert(nrpcs == 0 && !hpd_high && dcp->t8132_release_late && !dcp->typec_reconnect_wq.pending);
	/* It did not wait for the answer either. */
	assert(fence_wait_spent == 0);
}

/* The M4 backend's display goes and comes back (the detach wakes the waiters). */
static void m4_reattach(void)
{
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_generation++;
	afk_late_replies_wake(dcp->dptxep);
}

static void fence_cases(void)
{
	/* The replug's connect is held; the answer, whenever it comes, connects it. */
	held_replug();
	/* Meanwhile the old release's link reports are not acted on... */
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	answer();
	/* ... nor once its slot is free, until the work has taken the answer. */
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	run_port_work();
	assert(!dcp->t8132_release_late && dcp->typec_reconnect_wq.pending);
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && nrpcs == 4);
	assert(!dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	puts("ok fence: the replug connects once the old release is answered, however late");

	/*
	 * Answered with a refusal: the display is still requested. The port is
	 * the firmware's again, its release owed: the connect sends it first.
	 */
	held_replug();
	answer_refused();
	run_port_work();
	assert(nrpcs == 0 && !dcp->t8132_release_late && dcp->dptxport[0].release_owed);
	run_work();
	assert(!strcmp(rpcs[0], "release") && !strcmp(rpcs[1], "validate"));
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	puts("ok fence: an answer that refuses the release has it sent again, before the connect");

	/*
	 * Refused late, and the release sent again refused too, then the dock
	 * repeats its request, twice: neither release went through, so no
	 * connect call goes out, however often the work runs.
	 */
	held_replug();
	answer_refused();
	release_ret = -EIO;
	run_port_work();
	run_work();
	for (unsigned int i = 0; i < 2; i++) {
		dcp_typec_attach_repeated(dcp);
		run_port_work();
		if (dcp->typec_reconnect_wq.pending)
			run_work();
	}
	assert(rpc_seen("release") && !rpc_seen("validate") && !rpc_seen("hpd1"));
	assert(!hpd_high && !dcp->dptxport[0].connected && dcp->dptxport[0].release_owed);
	/* ... then the firmware takes it: the dock connects. */
	release_ret = 0;
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	puts("ok fence: refused late and again: no connect call until a release goes through");

	/* Refused late while the DPTX service is gone: owed until it is back, then sent first. */
	held_replug();
	{
		struct apple_epic_service *published = dcp->dptxport[0].service;

		dcp->dptxport[0].service = NULL;
		answer_refused();
		run_port_work();
		if (dcp->typec_reconnect_wq.pending)
			run_work();
		dcp_typec_attach_repeated(dcp);
		run_port_work();
		if (dcp->typec_reconnect_wq.pending)
			run_work();
		assert(nrpcs == 0 && !hpd_high && dcp->dptxport[0].release_owed);
		dcp->dptxport[0].service = published;
	}
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	run_work();
	assert(!strcmp(rpcs[0], "release") && !strcmp(rpcs[1], "validate") && hpd_high);
	puts("ok fence: refused while the service is gone: sent first once it is back");

	/* Another call's late answer says nothing of the release: still held. */
	held_replug();
	other_answer();
	run_port_work();
	assert(dcp->t8132_release_late && nrpcs == 0 && !dcp->typec_reconnect_wq.pending);
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	/* The late answer of an earlier release on the same ticket neither. */
	late_seq--;
	answer();
	run_port_work();
	assert(dcp->t8132_release_late && nrpcs == 0 && !hpd_high);
	puts("ok fence: another call's answer, or an older release's, keeps the port held");

	/* Answered between the timeout and the hold: the release that holds frees it. */
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	release_ret = -ETIMEDOUT;
	binding_live = false;
	at_release_timeout = answer;
	scoped_guard(mutex, &dcp->hpd_mutex)
		assert(dcp_dptx_release_locked(dcp, 0) == 0);
	assert(!dcp->t8132_release_late && !dcp->dptxport[0].release_owed);
	puts("ok fence: an answer before the hold is taken frees the port at once");

	/* The replug's tunnel goes before the answer: nothing to connect then. */
	held_replug();
	detach();
	answer();
	run_port_work();
	assert(!dcp->t8132_release_late && !dcp->typec_reconnect_wq.pending && !hpd_high);
	puts("ok fence: a display gone before the answer is not connected");

	/* The dock replaces the tunnel before the answer: the replacement connects. */
	held_replug();
	replace();
	answer();
	run_port_work();
	assert(dcp->typec_reconnect_wq.pending);
	assert(dcp->typec_reconnect_session.cookie == dcp->tb_generation);
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected);
	puts("ok fence: a replaced tunnel's replacement connects on the answer");

	/* The CRTC turned off before the answer: not woken, its power-on connects. */
	held_replug();
	dcp->typec_cable_connected = true;
	dpms_off();
	answer();
	run_port_work();
	assert(!dcp->t8132_release_late && !dcp->typec_reconnect_wq.pending && !hpd_high);
	puts("ok fence: a CRTC turned off is not woken by the answer");

	/* Never answered: the port is not used, however often the dock asks. */
	held_replug();
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	run_work();
	assert(nrpcs == 0 && !hpd_high && dcp->t8132_release_late);
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	puts("ok fence: a release never answered keeps the port unused");

	/* A connect paused before its checks does not clear a hold a detach just set. */
	release(false, true, -ETIMEDOUT, &j713_27);
	late_pending = true;
	binding_live = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	nrpcs = 0;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -EBUSY);
	assert(dcp->t8132_release_late && nrpcs == 0);
	puts("ok fence: only the answer frees a held port, never a connect");

	/* The M4 backend gives up on its compact orphans, as before. */
	setup(&j713_26);
	compact_orphans = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(orphans_dropped == 1 && hpd_high);
	/* A new attachment revokes the session and ends its wait at once. */
	setup(&j713_26);
	compact_orphans = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	at_fence_wait = m4_reattach;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -ESTALE);
	assert(fence_wait_spent == 0 && !hpd_high);
	/* So does the CRTC's power-off, for a connect that must not wake it. */
	setup(&j713_26);
	compact_orphans = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	at_fence_wait = dpms_off;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, true, false, NULL) == -ESTALE);
	assert(fence_wait_spent == 0 && !hpd_high);
	puts("ok fence: the M4 backend's wait, ended by its answers, a revocation or DPMS");
}

/*
 * The first release timed out on a gone tunnel, its late answer refused it,
 * and the replacement's connect sends it again, which times out too, with the
 * replacement bound: the port is held for that release's own answer.
 */
static void owed_retry_late(void)
{
	held_replug();
	answer_refused();
	release_ret = -ETIMEDOUT;
	run_port_work();
	assert(dcp->typec_reconnect_wq.pending && binding_live);
	run_work();
	assert(nrpcs == 1 && !strcmp(rpcs[0], "release") && late_pending);
	assert(dcp->t8132_release_late && !dcp->dptxport[0].release_owed);
	assert(!hpd_high && !dcp->dptxport[0].connected && !dcp->typec_reconnect_wq.pending);
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
}

static void owed_retry_cases(void)
{
	/*
	 * The dock repeats its request before the answer: nothing goes out,
	 * neither a release nor a connect call. The answer carries the
	 * release out: the replacement connects, with no release sent again.
	 */
	owed_retry_late();
	release_ret = 0;
	for (unsigned int i = 0; i < 2; i++) {
		dcp_typec_attach_repeated(dcp);
		run_port_work();
		if (dcp->typec_reconnect_wq.pending)
			run_work();
	}
	assert(nrpcs == 1 && !hpd_high && dcp->t8132_release_late);
	assert(dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	answer();
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	assert(nrpcs == 5 && rpc_count("release") == 1 && !strcmp(rpcs[1], "validate"));
	assert(!dcp->t8132_release_late && !dcp_t8132_link_report_late(dcp, "SetActiveLaneCount"));
	puts("ok owed retry: timed out with the replacement bound: held, repeated requests send nothing");

	/*
	 * The answer first: it carries the release out, and the work connects
	 * the replacement without a release a firmware would refuse.
	 */
	owed_retry_late();
	release_ret = -EIO;
	answer();
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	assert(rpc_count("release") == 1);
	puts("ok owed retry: its own answer frees the port, and no release goes out again");

	/* Refused again: sent once more, after that answer, then the connect. */
	owed_retry_late();
	release_ret = 0;
	answer_refused();
	run_port_work();
	assert(dcp->dptxport[0].release_owed && !dcp->t8132_release_late);
	run_work();
	assert(rpc_count("release") == 2 && !strcmp(rpcs[1], "release") && !strcmp(rpcs[2], "validate"));
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	puts("ok owed retry: refused again: sent once more once answered, then connected");

	/*
	 * Timed out, and a late refusal settles before the release call
	 * returns: the port is free, the release stays owed, and the connect
	 * stops until the work sends it again.
	 */
	held_replug();
	answer_refused();
	run_port_work();
	assert(dcp->typec_reconnect_wq.pending && binding_live);
	release_ret = -ETIMEDOUT;
	at_release_timeout = answer_refused;
	run_work();
	assert(nrpcs == 1 && !strcmp(rpcs[0], "release") && !late_pending);
	assert(!dcp->t8132_release_late && dcp->dptxport[0].release_owed);
	assert(!hpd_high && !dcp->dptxport[0].connected && !dcp->typec_reconnect_wq.pending);
	release_ret = 0;
	run_port_work();
	run_work();
	assert(rpc_count("release") == 2 && !strcmp(rpcs[1], "release") && !strcmp(rpcs[2], "validate"));
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	puts("ok owed retry: late refusal before return stops the connect and leaves the release owed");

	/* Unanswered, the replacement goes too: nothing connects, still held. */
	owed_retry_late();
	detach();
	assert(rpc_count("release") == 1 && dcp->t8132_release_late);
	answer();
	run_port_work();
	assert(!dcp->t8132_release_late && !dcp->typec_reconnect_wq.pending && !hpd_high);
	puts("ok owed retry: the replacement gone before the answer is not connected");

	/*
	 * The detach's release refused at once: the fabric keeps the route and
	 * sends the release again before the replacement takes the pipeline.
	 * Unanswered, it holds the port for the replacement as well.
	 */
	setup(&j713_27);
	dcp->dptxport[0].connected = true;
	binding_live = false;
	release_ret = -EIO;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == -EIO);
	assert(dcp->dptxport[0].connected && !dcp->t8132_release_late);
	release_ret = -ETIMEDOUT;
	assert(dcp_dptx_disconnect(dcp, 0) == 0);
	assert(dcp->t8132_release_late && !dcp->dptxport[0].connected);
	release_ret = 0;
	replug();
	nrpcs = 0;
	run_work();
	assert(nrpcs == 0 && !hpd_high);
	answer();
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && !rpc_seen("release"));
	puts("ok owed retry: a detach's release refused at once, sent again unanswered: held");

	/* A display still connected on a live or fixed link: its release's timeout, as before. */
	assert(release(true, true, -ETIMEDOUT, &j713_27) == -ETIMEDOUT && !dcp->t8132_release_late);
	assert(dcp->dptxport[0].connected && !dcp->dptxport[0].release_timed_out);
	assert(late_pending);
	/* The next connect must not resend a release while the ticketed call is still unanswered. */
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	nrpcs = 0; release_ret = 0;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(nrpcs == 0 && dcp->dptxport[0].connected);
	late_pending = false;
	assert(release(true, false, -ETIMEDOUT, &j713_27) == -ETIMEDOUT && !dcp->t8132_release_late);
	assert(dcp->dptxport[0].connected && !dcp->dptxport[0].release_timed_out);
	late_pending = false;
	puts("ok owed retry: a connected display's release on a live or fixed link fails as before");

	/*
	 * On another processor without a firmware-27 ticket, a timed-out
	 * release marks the port so the next connect releases it once and
	 * connects anew (e.g. once the firmware finished the earlier release
	 * late).
	 */
	assert(release(true, true, -ETIMEDOUT, &other_27) == -ETIMEDOUT);
	assert(dcp->dptxport[0].connected && dcp->dptxport[0].release_timed_out);
	assert(!dcp->dptxport[0].release_owed);
	late_pending = false;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	nrpcs = 0; release_ret = 0;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(rpc_count("release") == 1 && !strcmp(rpcs[0], "release") && !strcmp(rpcs[1], "validate"));
	assert(hpd_high && dcp->dptxport[0].connected && !dcp->dptxport[0].release_timed_out);
	puts("ok owed retry: a non-T8132 timed-out release is retried once by the next connect");

	/*
	 * T8132 without a firmware-27 ticket (port 1) with release_owed set
	 * and release_ret = -ETIMEDOUT: release_timed_out is not set, and the
	 * next connect sends the owed release once, never twice.
	 */
	setup(&j713_27);
	dcp->dptxport[1].service = &service;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	set_hpd_high_ret = -EIO; release_ret = -ETIMEDOUT;
	assert(dcp_dptx_connect_raw(dcp, 1, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -EIO);
	assert(!dcp->dptxport[1].connected && dcp->dptxport[1].release_owed);
	assert(!dcp->dptxport[1].release_timed_out);
	late_pending = false;
	nrpcs = 0; set_hpd_high_ret = 0; release_ret = 0;
	assert(dcp_dptx_connect_raw(dcp, 1, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(rpc_count("release") == 1 && !strcmp(rpcs[0], "release") && !strcmp(rpcs[1], "validate"));
	assert(hpd_high && dcp->dptxport[1].connected && !dcp->dptxport[1].release_owed);

	/* Even if connected and release_owed are both set on a timed-out release, never send two releases. */
	setup(&j713_27);
	dcp->dptxport[1].service = &service;
	dcp->dptxport[1].connected = true;
	dcp->dptxport[1].release_owed = true;
	dcp->typec_cable_connected = true;
	release_ret = -ETIMEDOUT;
	scoped_guard(mutex, &dcp->hpd_mutex) {
		assert(dcp_dptx_release_locked(dcp, 1) == -ETIMEDOUT);
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	}
	assert(!dcp->dptxport[1].release_timed_out);
	late_pending = false;
	/* Also check the connect-side guard directly: both flags set must not fire both release paths. */
	dcp->dptxport[1].release_timed_out = true;
	nrpcs = 0; release_ret = 0;
	assert(dcp_dptx_connect_raw(dcp, 1, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(rpc_count("release") <= 1);
	puts("ok owed retry: -ETIMEDOUT with release_owed does not fire both release paths");
}

/* The firmware falls silent with the next release, for silent_ms (0: for good). */
static unsigned long silent_ms;
static unsigned long silent_from;
static void silent_at_release(const char *what)
{
	if (strcmp(what, "release"))
		return;
	at_rpc = NULL;
	silent_from = jiffies;
	answers_at = jiffies + (silent_ms ?: 1000000);
}
/* Another processor's display attached; @fails tries fail before the release that goes unanswered. */
static void late_release(unsigned int fails, unsigned long ms)
{
	setup(&other_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	set_hpd_high_ret = -EIO;
	for (unsigned int i = 0; i < fails; i++)
		run_work();
	silent_ms = ms;
	at_rpc = silent_at_release;
	run_work();
	set_hpd_high_ret = 0;
	assert(!at_rpc && !dcp->dptxport[0].connected && service.pending == 1);
	assert(jiffies == silent_from + 1000);
}
/* Runs the reconnect work until it stops; returns its tries. */
static unsigned int run_tries(void)
{
	unsigned int tries = 0;

	while (dcp->typec_reconnect_wq.pending) {
		run_work();
		assert(++tries < 30);
	}
	return tries;
}
/* A display attached now fails for a reason of its own: the usual budget. */
static void usual_budget(void)
{
	answers_at = jiffies;
	validate_ret = -EIO;
	assert(run_tries() == DPTX_RECONNECT_RETRIES);
	validate_ret = 0;
}
static void late_release_cases(void)
{
	static const unsigned int answers[] = { 1500, 5000, 10000, 14500, 15000, 0 };
	unsigned long until;

	/* However many tries failed before, it connects once the firmware answers. */
	for (unsigned int fails = 0; fails < DPTX_RECONNECT_RETRIES; fails++) {
		for (unsigned int i = 0; i < 6; i++) {
			unsigned int releases;

			late_release(fails, answers[i]);
			releases = rpc_count("release");
			until = jiffies + DPTX_RECONNECT_LATE_WINDOW;
			run_tries();
			assert(dcp->dptxport[0].connected == !!answers[i]);
			/* A try that validates nothing requests and releases nothing. */
			assert(rpc_count("release") == releases);
			assert(!dcp->typec_late_answer.open);
			/* Bounded: the last try starts within the delay after the time ends. */
			assert(time_before(jiffies, until + DPTX_RECONNECT_DELAY + 2000));
			assert(answers[i] || time_after_eq(jiffies, until));
			assert(most_pending <= DPTX_RECONNECT_MAX_PENDING + 1);
		}
	}
	puts("ok late release: waited out for 15 s from the release, however many tries failed before");

	/* Validate and connect answered, request and release not: two slots a try. */
	for (unsigned int i = 0; i < 6; i++) {
		late_release(0, answers[i]);
		display_silent = true;
		until = jiffies + DPTX_RECONNECT_LATE_WINDOW;
		run_tries();
		assert(dcp->dptxport[0].connected == !!answers[i]);
		assert(most_pending <= DPTX_RECONNECT_MAX_PENDING + 1);
		assert(time_before(jiffies, until + DPTX_RECONNECT_DELAY + 3000));
		assert(answers[i] || most_pending == DPTX_RECONNECT_MAX_PENDING + 1);
	}
	/* Full: a new request sends nothing until the firmware answers. */
	nrpcs = 0;
	dcp_queue_typec_reconnect(dcp, 0);
	assert(run_tries() == DPTX_RECONNECT_RETRIES && !nrpcs);
	dcp_queue_typec_reconnect(dcp, 0);
	run_work();
	assert(!nrpcs && dcp->typec_reconnect_wq.pending);
	answers_at = jiffies;
	assert(run_tries() == 1 && dcp->dptxport[0].connected);
	/* A display already connected is not refused for them. */
	service.pending = DPTX_RECONNECT_MAX_PENDING;
	answers_at = jiffies + 1000000;
	nrpcs = 0;
	dcp_queue_typec_reconnect(dcp, 0);
	assert(run_tries() == 1 && !nrpcs && dcp->dptxport[0].connected);

	/* A tiled display's second half has slots of its own, kept free as well. */
	setup(&other_27);
	dcp->typec_cable_connected = dcp->split.active = display_silent = true;
	dcp->dptxport[1].service = silent_service = &tile_service;
	answers_at = jiffies + 1000000;
	dcp_typec_attach_deferred(dcp);
	for (unsigned int i = 0; i < 4; i++) {
		unsigned int tries = run_tries();

		/* Its first unanswered call gives it the time as well; full, nothing is sent. */
		assert(i ? tries == DPTX_RECONNECT_RETRIES : tries > DPTX_RECONNECT_RETRIES);
		assert(dcp->dptxport[0].connected && !dcp->dptxport[1].connected);
		dcp_queue_typec_reconnect(dcp, 0);
	}
	assert(most_pending == DPTX_RECONNECT_MAX_PENDING && !service.pending);
	answers_at = jiffies;
	assert(run_tries() == 1 && dcp->dptxport[1].connected);
	puts("ok late release: unanswered tries leave command slots free, and wait for the answers");

	/* A detach that was not answered: the connect sends the release again. */
	setup(&other_27);
	dcp->typec_cable_connected = true;
	dcp->dptxport[0].connected = dcp->dptxport[0].release_timed_out = true;
	dcp_typec_attach_deferred(dcp);
	silent_ms = 15000;
	at_rpc = silent_at_release;
	run_tries();
	assert(dcp->dptxport[0].connected && !dcp->dptxport[0].release_timed_out && hpd_high);
	assert(most_pending <= DPTX_RECONNECT_MAX_PENDING + 1);
	puts("ok late release: one sent again for the display before is waited out too");

	/* The detach ends it, answered or not: the next attachment is not concerned. */
	for (unsigned int answered = 0; answered < 2; answered++) {
		late_release(0, answered ? 1500 : 0);
		if (answered)
			jiffies += 1000;
		assert(dcp_dptx_unplug_oob(&pdev, 0) == 0 && !dcp->typec_reconnect_wq.pending);
		binding_live = true;
		dcp->typec_cable_connected = true;
		dcp_typec_attach_deferred(dcp);
		usual_budget();
	}
	/* So does the end of the firmware session, with the cable left attached... */
	late_release(0, 0);
	dcp_disable_typec_work(dcp, false);
	dcp_enable_typec_work(dcp);
	dcp_queue_typec_reconnect(dcp, 0);
	usual_budget();
	/* ...or the port's service closed by the firmware: nothing is left to answer. */
	late_release(0, 0);
	dcp->dptxport[0].service = NULL;
	assert(run_tries() == DPTX_RECONNECT_RETRIES - 1);
	puts("ok late release: ended by the detach, the end of the session and a closed service");

	/* Its time over, or the display connected: a later request has the usual budget. */
	late_release(0, 0);
	run_tries();
	dcp_queue_typec_reconnect(dcp, 0);
	usual_budget();
	late_release(0, 1500);
	run_tries();
	assert(dcp->dptxport[0].connected);
	dcp->dptxport[0].connected = false;
	dcp_queue_typec_reconnect(dcp, 0);
	usual_budget();
	/* Run out with no try left to see it: the next late release has its own time. */
	late_release(0, 1500);
	cancel_delayed_work(&dcp->typec_reconnect_wq);
	jiffies += DPTX_RECONNECT_LATE_WINDOW;
	dcp_queue_typec_reconnect(dcp, 0);
	set_hpd_high_ret = -EIO;
	silent_ms = 15000;
	at_rpc = silent_at_release;
	run_work();
	set_hpd_high_ret = 0;
	run_tries();
	assert(dcp->dptxport[0].connected);
	puts("ok late release: over with its time or a connect, and a later one starts anew");
}

/* Connects outside the reconnect work: dcp_tb_connect_oob(), dcp_poweron() and others. */
static void new_attachment(void)
{
	binding_live = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp_typec_attach_locked(dcp);
}
static void sync_slot_cases(void)
{
	struct dcp_fabric_session session;
	bool retryable = false;
	unsigned int refused = 0;

	/* Unanswered commands outlive the detach: replugs do not use up the slots. */
	setup(&other_27);
	answers_at = jiffies + 1000000;
	display_silent = true;
	for (unsigned int i = 0; i < 12; i++) {
		unsigned int before;
		int ret;

		new_attachment();
		before = nrpcs = 0;
		ret = dcp_dptx_connect_attached(dcp, 0);
		assert(ret == -ETIMEDOUT || (ret == -EBUSY && nrpcs == before));
		refused += ret == -EBUSY;
		assert(dcp->typec_reconnect_wq.pending && dcp->typec_reconnect_wq.delay == DPTX_RECONNECT_DELAY);
		assert(!dcp->typec_reconnect_tries);
		if (i < 11)
			assert(dcp_dptx_unplug_oob(&pdev, 0) == 0 && !dcp->typec_reconnect_wq.pending);
	}
	assert(refused == 8 && most_pending == DPTX_RECONNECT_MAX_PENDING);
	answers_at = jiffies;
	assert(run_tries() == 1 && dcp->dptxport[0].connected);

	/* Callers that do not retry themselves have the work do it too. */
	setup(&other_27);
	new_attachment();
	service.pending = DPTX_RECONNECT_MAX_PENDING;
	answers_at = jiffies + 1500;
	assert(dcp_dptx_connect(dcp, 0) == -EBUSY && !nrpcs);
	assert(dcp->typec_reconnect_wq.pending && !dcp->typec_reconnect_recovery);
	run_tries();
	assert(dcp->dptxport[0].connected);
	/* A recovery's stays one: it does not wake a CRTC turned off. */
	setup(&other_27);
	new_attachment();
	service.pending = DPTX_RECONNECT_MAX_PENDING;
	answers_at = jiffies + 500;
	scoped_guard(mutex, &dcp->hpd_mutex)
		session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, &retryable, &session, true, true, false, NULL) == -EBUSY && !nrpcs);
	assert(retryable && dcp->typec_reconnect_wq.pending);
	dcp->typec_crtc_off = true;
	run_work();
	assert(!nrpcs && !dcp->dptxport[0].connected);

	/* What the work connects only once, or not at all, is not held back. */
	for (unsigned int i = 0; i < 2; i++) {
		setup(i ? &other_27 : &j713_27);
		new_attachment();
		fixed_output = i;
		service.pending = DPTX_RECONNECT_MAX_PENDING;
		answers_at = jiffies + 1000000;
		silent_service = &tile_service;
		/* The model trains no link for fixed HDMI, whose HPD it does not have. */
		assert(dcp_dptx_connect(dcp, 0) == (fixed_output ? -ETIMEDOUT : 0) && rpc_seen("request"));
		assert(service.pending == DPTX_RECONNECT_MAX_PENDING && !dcp->typec_reconnect_wq.pending);
	}
	puts("ok sync connect: leaves command slots free as well, and is tried again by the work");
}

/* A replug between a connect's last check of its session and its release. */
static void silent_replug(void)
{
	assert(dcp_dptx_unplug_oob(&pdev, 0) == 0);
	new_attachment();
	answers_at = jiffies + 1000000;
}
static void replug_after_check(void)
{
	waited_lock = &dcp->hpd_mutex;
	waiter = silent_replug;
}
/* DPMS off and on while a connect waits for its link; the power-on's connect fails. */
static int poweron_ret;
static bool dpms_off_silent;
static void dpms_cycle(void)
{
	if (dpms_off_silent) {
		answers_at = jiffies + 1000000;
		display_silent = true;
	}
	dpms_off();
	dcp->typec_crtc_off = false;
	answers_at = jiffies + 1000000;
	display_silent = true;
	poweron_ret = dcp_dptx_connect(dcp, 0);
	/* The waiting connect sees a link all the same. */
	complete(&dcp->dptxport[0].linkcfg_completion);
}
static void sync_connected(void) { assert(dcp_dptx_connect(dcp, 0) == 0 && dcp->typec_late_answer.open); }
static void sync_late_release_cases(void)
{
	unsigned long until;
	u64 before;

	/* Its retries cancelled by DPMS, its time over: the power-on's connect has its own. */
	late_release(0, 1500);
	cancel_delayed_work(&dcp->typec_reconnect_wq);
	jiffies += DPTX_RECONNECT_LATE_WINDOW;
	display_silent = true;
	answers_at = jiffies + 13000;
	assert(dcp_dptx_connect_attached(dcp, 0) == -ETIMEDOUT);
	assert(dcp->typec_late_answer.open && time_before(jiffies, dcp->typec_late_answer.until));
	run_tries();
	assert(dcp->dptxport[0].connected);
	/* Within its time a connect does not extend it... */
	late_release(0, 0);
	until = dcp->typec_late_answer.until;
	display_silent = true;
	assert(dcp_dptx_connect_attached(dcp, 0) == -ETIMEDOUT);
	assert(dcp->typec_late_answer.open && dcp->typec_late_answer.until == until);
	/* ...nor does a retry whose release goes unanswered past its end. */
	jiffies = until - DPTX_RECONNECT_DELAY - 500;
	run_work();
	assert(time_after_eq(jiffies, until) && dcp->typec_late_answer.until == until);
	assert(rpc_count("release") == 3);
	run_tries();
	assert(dcp->typec_late_answer.until == until && !dcp->typec_late_answer.open);
	puts("ok sync connect: starts a time that is over anew, extends none, nor does a retry");

	/* A replug as a connect withdraws: its unanswered release is not the new display's. */
	setup(&other_27);
	new_attachment();
	link_comes = false;
	at_link_wait = replug_after_check;
	dcp_dptx_connect(dcp, 0);
	assert(!waiter && rpc_count("release") >= 2 && dcp->typec_generation == 43);
	assert(!dcp->typec_late_answer.open);
	puts("ok late release: not taken for the next attachment's");

	/* Connected outside the work: over as well. */
	late_release(0, 1500);
	jiffies = answers_at;
	cancel_delayed_work(&dcp->typec_reconnect_wq);
	assert(dcp->typec_late_answer.open && dcp_dptx_connect_attached(dcp, 0) == 0);
	assert(dcp->dptxport[0].connected && !dcp->typec_late_answer.open);
	/* Not by a connect that finds another one still waiting for the link. */
	late_release(0, 1500);
	at_link_wait = sync_connected;
	assert(run_tries() == 1 && !at_link_wait);
	assert(dcp->dptxport[0].connected && !dcp->typec_late_answer.open);
	/* Nor by one whose display DPMS released meanwhile, the release answered or not. */
	for (unsigned int silent = 0; silent < 2; silent++) {
		setup(&other_27);
		new_attachment();
		dcp_queue_typec_reconnect(dcp, 0);
		dpms_off_silent = silent;
		at_link_wait = dpms_cycle;
		run_work();
		assert(!at_link_wait && poweron_ret == -ETIMEDOUT);
		assert(dcp->dptxport[0].connected == silent && dcp->dptxport[0].release_timed_out == silent);
		assert(dcp->typec_late_answer.open);
	}
	/* Nor by one of the attachment before. */
	setup(&other_27);
	new_attachment();
	before = dcp->typec_generation;
	silent_replug();
	answers_at = jiffies;
	assert(dcp_dptx_connect(dcp, 0) == 0);
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp_typec_answer_late_locked(dcp);
	dcp_typec_answer_late_end(dcp, before);
	assert(dcp->typec_late_answer.open);
	dcp_typec_answer_late_end(dcp, dcp->typec_generation);
	assert(!dcp->typec_late_answer.open);
	/* Nor by the first half of a tiled display: the second has the rest of the time. */
	late_release(0, 1500);
	jiffies = answers_at;
	dcp->split.active = true;
	dcp->dptxport[1].service = silent_service = &tile_service;
	answers_at = jiffies + 11500;
	until = dcp->typec_late_answer.until;
	assert(run_tries() > DPTX_RECONNECT_RETRIES);
	assert(dcp->dptxport[0].connected && dcp->dptxport[1].connected && !dcp->typec_late_answer.open);
	assert(dcp->typec_late_answer.until == until);
	puts("ok late release: ended by the connect that brings the display up, and by no other");
}

/* A connect that fails once its display is requested releases it as a detach does. */
static void failed_connect_cases(void)
{
	/*
	 * Revoked after Request, the release unanswered: the port is held, and
	 * the replacement does not use it until the answer.
	 */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	revoke_after = "request"; at_rpc = revoke_at;
	release_ret = -ETIMEDOUT;
	run_work();
	assert(rpc_seen("release") && dcp->t8132_release_late);
	assert(!dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	at_rpc = NULL;
	late_pending = true;
	replace();
	nrpcs = 0;
	release_ret = 0;
	run_work();
	assert(nrpcs == 0 && !hpd_high);
	answer();
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected);
	puts("ok failed connect: revoked after Request, release unanswered: the port is held");

	/* HPD refused on a live link, the release refused too: owed to the detach. */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	set_hpd_high_ret = -EIO; release_ret = -EIO;
	run_work();
	assert(!dcp->dptxport[0].connected && dcp->dptxport[0].release_owed);
	nrpcs = 0; release_ret = 0;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0);
	assert(rpc_seen("release") && !dcp->dptxport[0].release_owed);
	/* ... or to the next connect, which sends it first. */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	set_hpd_high_ret = -EIO; release_ret = -EIO;
	run_work();
	nrpcs = 0; release_ret = 0; set_hpd_high_ret = 0;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(!strcmp(rpcs[0], "release") && !strcmp(rpcs[1], "validate") && hpd_high);
	assert(!dcp->dptxport[0].release_owed);
	/* A release owed and refused again: no connect. */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	set_hpd_high_ret = -EIO; release_ret = -EIO;
	run_work();
	nrpcs = 0; set_hpd_high_ret = 0;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -EIO);
	assert(nrpcs == 1 && dcp->dptxport[0].release_owed && !hpd_high);
	puts("ok failed connect: a release refused is owed to the next release or connect");

	/*
	 * On any other processor a failed connect's release is sent once and
	 * its answer ignored: refused, it keeps neither the detach's route nor
	 * the next connect.
	 */
	setup(&other_27);
	dcp->external_link_ready = true; /* Stale state from a previous connection. */
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	set_hpd_high_ret = -EIO; release_ret = -EIO;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -EIO);
	assert(rpc_count("release") == 1);
	assert(!dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	assert(!dcp->external_link_ready);
	nrpcs = 0; set_hpd_high_ret = 0;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(!rpc_seen("release") && hpd_high && dcp->dptxport[0].connected);
	assert(dcp->external_link_ready);
	release_ret = 0;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0);
	assert(!dcp->external_link_ready);
	setup(&other_27);
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	set_hpd_high_ret = -EIO; release_ret = -EIO;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -EIO);
	nrpcs = 0;
	assert(dcp_dptx_disconnect_oob(&pdev, 0) == 0 && !rpc_seen("release"));
	puts("ok failed connect: another processor's refused release keeps nothing");

	/*
	 * HPD refused on a live link, the release unanswered: the port is
	 * held, a repeated request sends nothing, and the answer connects
	 * the display with no release sent again.
	 */
	setup(&j713_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	set_hpd_high_ret = -EIO; release_ret = -ETIMEDOUT;
	run_work();
	assert(dcp->t8132_release_late && late_pending);
	assert(!dcp->dptxport[0].connected && !dcp->dptxport[0].release_owed);
	nrpcs = 0; set_hpd_high_ret = 0; release_ret = 0;
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	if (dcp->typec_reconnect_wq.pending)
		run_work();
	assert(nrpcs == 0 && !hpd_high);
	answer();
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected && !rpc_seen("release"));
	puts("ok failed connect: its release unanswered on a live link holds the port");
}

/* The DPTX service's publication, or a repeated request, connects a display left waiting. */
static void resume_cases(void)
{
	struct apple_epic_service *published = dcp->dptxport[0].service;

	setup(&j713_27);
	dcp->typec_cable_connected = true;
	published = dcp->dptxport[0].service;
	dcp->dptxport[0].service = NULL;
	dcp_typec_attach_deferred(dcp);
	run_work();
	assert(nrpcs == 0 && !dcp->typec_reconnect_wq.pending);
	/* dptxport_init(): the service is published. */
	dcp->dptxport[0].service = published;
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	run_work();
	assert(hpd_high && dcp->dptxport[0].connected);
	/* A repeat for a display connected already does nothing more. */
	nrpcs = 0;
	dcp_typec_attach_repeated(dcp);
	run_port_work();
	assert(!dcp->typec_reconnect_wq.pending && nrpcs == 0);
	puts("ok resume: the service's publication connects a display that came first");

	/* The M4 backend has its own: nothing queued. */
	setup(&j713_26);
	dcp_typec_attach_repeated(dcp);
	assert(!dcp->t8132_port_work.queued);
	puts("ok resume: firmware 27 only");
}

/*
 * The display processor's component unbinds with a release unanswered: its
 * late answer, the service's publication and a repeated request queue no
 * work from then (the DCP may be freed before a work would run), and the
 * next bind takes the answer, kept in its ticket.
 */
static void lifetime_cases(void)
{
	held_replug();
	dcp->hdmi_reclaim_wq.queued = 1;
	dcp_disable_typec_work(dcp, true);
	/* The HDMI reclaim stops with the Type-C work: nothing queued, nothing queues it. */
	assert(dcp->hdmi_reclaim_wq.disabled == 1 && !dcp->hdmi_reclaim_wq.queued);
	assert(!schedule_work(&dcp->hdmi_reclaim_wq));
	answer();
	dcp_typec_attach_repeated(dcp);
	assert(!dcp->t8132_port_work.queued && dcp->t8132_release_late);
	dcp_enable_typec_work(dcp);
	assert(!dcp->hdmi_reclaim_wq.disabled);
	run_port_work();
	assert(!dcp->t8132_release_late && !dcp->dptxport[0].release_owed);
	puts("ok lifetime: nothing queues the port work after unbind; the next bind takes the answer");
}

/* A monitor on the port itself, no tunnel: its link comes up, or not. */
static int connect_direct(struct device_node *node, bool link)
{
	setup(node);
	dcp->dptx_tunnel = false;
	dcp->typec_cable_connected = true;
	link_comes = link;
	return dcp_dptx_connect_raw(dcp, 0, NULL, NULL, true, false, false, NULL);
}

/* The Type-C work stops for a sleep and starts again, DCP's last report being @state. */
static void sleep_and_resume(unsigned int state)
{
	setup(&other_27);
	dcp->dptx_tunnel = false;
	dcp->typec_cable_connected = true;
	dcp->typec_fw_state = state;
	dcp_disable_typec_work(dcp, false);
	assert(!relink_attaches);
	dcp_enable_typec_work(dcp);
	/* The display is connected again either way. */
	assert(dcp->typec_reconnect_wq.pending);
}

/*
 * DCP's report of a display is waited for once its link is up, from every
 * place that brings it up, and only then: without the wait, a display that is
 * never reported stays dark until its cable is replugged.
 */
static void report_cases(void)
{
	static struct device_node *const nodes[] = { &j713_27, &other_27 };

	for (unsigned int i = 0; i < 2; i++) {
		/* The link comes up: waited for once, after the last DPTX call. */
		assert(connect_direct(nodes[i], true) == 0);
		assert(hpd_high && dcp->dptxport[0].connected && link_waits == 1);
		assert(report_waits == 1 && report_wait_rpcs == nrpcs);

		/* Lit already, by a connect revoked in its link wait, which waited for no report. */
		report_waits = nrpcs = 0;
		assert(dcp_dptx_connect_raw(dcp, 0, NULL, NULL, true, false, false, NULL) == 0);
		assert(nrpcs == 0 && report_waits == 1);

		/* The link never comes up: there is nothing to report. */
		assert(connect_direct(nodes[i], false) != 0);
		assert(link_waits == 1 && !dcp->dptxport[0].connected && !report_waits);
	}
	puts("ok report: waited for once per link that comes up, never without one");

	/* Never reported since boot; and reported before, then gone (one unplug). */
	sleep_and_resume(0);
	assert(relink_attaches == 1 && relink_attached == dcp->typec_generation);
	sleep_and_resume(1 << 1);
	assert(relink_attaches == 1 && relink_attached == dcp->typec_generation);
	/* Reported, and still there: no new attachment. */
	sleep_and_resume(1 << 1 | DCP_TYPEC_FW_CONNECTED);
	assert(!relink_attaches);
	/* No cable: nothing is attached, and nothing connected. */
	setup(&other_27);
	dcp->dptx_tunnel = false;
	dcp_disable_typec_work(dcp, false);
	dcp_enable_typec_work(dcp);
	assert(!relink_attaches && !dcp->typec_reconnect_wq.pending);
	puts("ok report: the Type-C work starts with a display DCP does not report: attached anew");
}

/*
 * The M4 backend's compact transport: revoked right after the connect's own
 * admission check, before its call is queued, the call is refused at its
 * first fragment, under the provider's admission; revoked while the call
 * waits for ring space, which it does outside the admission, the next try
 * is refused. Nothing goes out for the revoked binding, and no message is
 * left half sent.
 */
static void compact_cases(void)
{
	unsigned int revoked = 0;

	for (unsigned int i = 1; i <= 8; i++) {
		setup(&j713_26);
		compact_mode = dptxep.compact = true;
		dcp->typec_cable_connected = true;
		scoped_guard(mutex, &dcp->hpd_mutex)
			dcp->typec_reconnect_session = dcp_session_locked(dcp);
		revoke_after_checks = i;
		dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL);
		if (revoked_at < 0)
			continue;
		revoked++;
		/* After the revocation only the release of a display requested goes out. */
		for (unsigned int k = revoked_at; k < nrpcs; k++)
			assert(!strcmp(rpcs[k], "release"));
		assert(!desyncs && !dcp->dptx_gate_lock.held);
	}
	assert(revoked >= 4);
	puts("ok compact: revoked right after its admission check: its call is refused at the ring");

	setup(&j713_26);
	compact_mode = dptxep.compact = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	ring_full = 1;
	at_sleep = revoke;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == -ESTALE);
	assert(nrpcs == 0 && space_waits == 1 && !desyncs && !hpd_high);
	puts("ok compact: revoked while its call waits for ring space: refused at the next try");

	/* A live binding: every call goes out at its first fragment, under the admission. */
	setup(&j713_26);
	compact_mode = dptxep.compact = true;
	dcp->typec_cable_connected = true;
	scoped_guard(mutex, &dcp->hpd_mutex)
		dcp->typec_reconnect_session = dcp_session_locked(dcp);
	ring_full = 2;
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &dcp->typec_reconnect_session, true, false, false, NULL) == 0);
	assert(hpd_high && gated_calls == 5 && rpc_seen("connect") && rpc_seen("request"));
	assert(space_waits == 1 && !desyncs && !dcp->tb_lock.held);
	puts("ok compact: a live binding's calls go out, waiting for ring space outside the admission");
}
/* The provider hands over a replacement tunnel while the firmware is still silent. */
static void silent_replacement(unsigned long ms)
{
	setup(&other_27);
	dcp->typec_cable_connected = true;
	dcp_typec_attach_deferred(dcp);
	link_comes = false;
	at_link_wait = revoke;
	silent_ms = ms;
	at_rpc = silent_at_release;
	run_work();
	/* The first tunnel withdrawn before its link, its release not answered. */
	assert(!at_rpc && !at_link_wait && rpc_count("release") == 1 && service.pending == 1);
	assert(dcp->typec_late_answer.open && dcp->typec_late_answer.generation == dcp->typec_generation);
	link_comes = true;
	replace();
	assert(dcp->typec_late_answer.generation != dcp->typec_generation);
	nrpcs = 0;
}
static void replacement_cases(void)
{
	static const unsigned int answers[] = { 5000, 12000, 13000, 14000, 15000, 0 };
	struct dcp_fabric_session session;
	unsigned long until, silent_end;
	unsigned int tries;

	/* It connects once the firmware answers, though its own tries request no display. */
	for (unsigned int i = 0; i < 6; i++) {
		silent_replacement(answers[i]);
		run_work();
		assert(!strcmp(rpcs[0], "validate") && nrpcs == 1);
		assert(dcp->typec_late_answer.open &&
		       dcp->typec_late_answer.generation == dcp->typec_generation);
		until = dcp->typec_late_answer.until;
		assert(until == jiffies + DPTX_RECONNECT_LATE_WINDOW);
		while (dcp->typec_reconnect_wq.pending) {
			run_work();
			/* No try starts the time again, not even one that ends after it. */
			assert(dcp->typec_late_answer.until == until);
		}
		assert(dcp->dptxport[0].connected == !!answers[i]);
		assert(!dcp->typec_late_answer.open && !rpc_count("release"));
		assert(time_before(jiffies, until + DPTX_RECONNECT_DELAY + 2000));
		assert(answers[i] || time_after_eq(jiffies, until));
		assert(most_pending <= DPTX_RECONNECT_MAX_PENDING + 1);
		/* The late answer frees every slot. */
		if (answers[i])
			assert(!service.pending);
	}
	/* Given up: another request has the usual budget, and sends nothing while full. */
	assert(service.pending == DPTX_RECONNECT_MAX_PENDING);
	nrpcs = 0;
	dcp_queue_typec_reconnect(dcp, 0);
	assert(run_tries() == DPTX_RECONNECT_RETRIES && !nrpcs && !dcp->typec_late_answer.open);
	puts("ok replacement: connects once the firmware is done with the tunnel before, in one bounded time");

	/* The connect call unanswered after an answered validate: the same time. */
	setup(&other_27);
	new_attachment();
	silent_call = "connect";
	answers_at = silent_end = jiffies + 14000;
	dcp_queue_typec_reconnect(dcp, 0);
	run_work();
	assert(nrpcs == 2 && service.pending == 1 && dcp->typec_late_answer.open);
	until = dcp->typec_late_answer.until;
	tries = 1 + run_tries();
	assert(tries > DPTX_RECONNECT_RETRIES && dcp->dptxport[0].connected);
	assert(time_after_eq(jiffies, silent_end) && dcp->typec_late_answer.until == until);
	assert(!dcp->typec_late_answer.open && !service.pending);
	/* ... and bounded too. */
	setup(&other_27);
	new_attachment();
	silent_call = "connect";
	answers_at = jiffies + 1000000;
	dcp_queue_typec_reconnect(dcp, 0);
	run_work();
	until = dcp->typec_late_answer.until;
	run_tries();
	assert(dcp->typec_late_answer.until == until && !dcp->typec_late_answer.open);
	assert(time_before(jiffies, until + DPTX_RECONNECT_DELAY + 2000));
	assert(most_pending <= DPTX_RECONNECT_MAX_PENDING + 1);
	puts("ok replacement: an unanswered connect call is waited out as an unanswered validate");

	/* A failure the firmware did answer keeps the usual budget. */
	for (unsigned int i = 0; i < 2; i++) {
		setup(&other_27);
		new_attachment();
		*(i ? &connect_ret : &validate_ret) = -EIO;
		dcp_queue_typec_reconnect(dcp, 0);
		assert(run_tries() == DPTX_RECONNECT_RETRIES && !dcp->typec_late_answer.open);
	}
	puts("ok replacement: a refused validate or connect call keeps the usual budget");

	/* A detach during the time waits for the try that runs, and ends the tries. */
	silent_replacement(0);
	run_work();
	assert(dcp->typec_late_answer.open && dcp->typec_reconnect_wq.pending);
	until = jiffies;
	assert(dcp_dptx_unplug_oob(&pdev, 0) == 0);
	assert(jiffies == until && !dcp->typec_reconnect_wq.pending);
	assert(dcp->typec_late_answer.generation != dcp->typec_generation);
	binding_live = true;
	dcp_typec_attach_deferred(dcp);
	usual_budget();
	puts("ok replacement: a detach ends its time");

	/* T8132 still waits for a fresh event, not a timer. */
	setup(&j713_27);
	new_attachment();
	answers_at = jiffies + 1000000;
	dcp_queue_typec_reconnect(dcp, 0);
	assert(run_tries() == 1 && nrpcs == 1);
	puts("ok replacement: a T8132 tunnel is not tried again");

	/*
	 * A tiled display: port 1's last release unanswered, which leaves it
	 * connected, while port 0 comes back. The time stays until port 1 is
	 * released and connected as well.
	 */
	late_release(0, 1500);
	dcp->split.active = true;
	dcp->dptxport[1].service = silent_service = &tile_service;
	dcp->dptxport[1].connected = dcp->dptxport[1].release_timed_out = true;
	until = dcp->typec_late_answer.until;
	jiffies = answers_at;
	answers_at = until - 500;
	scoped_guard(mutex, &dcp->hpd_mutex)
		session = dcp_session_locked(dcp);
	assert(dcp_dptx_connect_raw(dcp, 0, NULL, &session, true, true, false, NULL) == 0);
	assert(dcp->dptxport[0].connected && dcp->typec_late_answer.open);
	tries = run_tries();
	assert(tries > DPTX_RECONNECT_RETRIES);
	assert(dcp->dptxport[1].connected && !dcp->dptxport[1].release_timed_out);
	assert(!dcp->typec_late_answer.open && dcp->typec_late_answer.until == until);
	/* Port 1 silent for good: the time ends all the same. */
	late_release(0, 1500);
	dcp->split.active = true;
	dcp->dptxport[1].service = silent_service = &tile_service;
	dcp->dptxport[1].connected = dcp->dptxport[1].release_timed_out = true;
	until = dcp->typec_late_answer.until;
	jiffies = answers_at;
	answers_at = jiffies + 1000000;
	run_tries();
	assert(dcp->dptxport[0].connected && dcp->dptxport[1].release_timed_out);
	assert(!dcp->typec_late_answer.open && dcp->typec_late_answer.until == until);
	assert(time_before(jiffies, until + DPTX_RECONNECT_DELAY + 2000));
	assert(most_pending <= DPTX_RECONNECT_MAX_PENDING);
	/* Port 1 alone silent, no time started before: its own validate starts it. */
	setup(&other_27);
	new_attachment();
	dcp->split.active = true;
	dcp->dptxport[1].service = silent_service = &tile_service;
	answers_at = jiffies + 14000;
	dcp_queue_typec_reconnect(dcp, 0);
	assert(run_tries() > DPTX_RECONNECT_RETRIES);
	assert(dcp->dptxport[0].connected && dcp->dptxport[1].connected && !dcp->typec_late_answer.open);
	/* A mark left on port 1 by a session that ended is not an unanswered release. */
	late_release(0, 1500);
	dcp->dptxport[1].release_timed_out = true;
	run_tries();
	assert(dcp->dptxport[0].connected && !dcp->typec_late_answer.open);
	puts("ok tiled: the time stays until neither port has an unanswered release");
}

static void t6020_attachment(void)
{
	static struct device_node m2 = { "apple,t6020-dcpext", false };

	setup(&m2);
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	t6020_flow = true;
	new_attachment();
}

static void t6020_cases(void)
{
	/* Inline attach fails. The same tunnel stays up until firmware answers. */
	for (unsigned int i = 0; i < 3; i++) {
		t6020_attachment();
		if (i == 2) {
			set_hpd_high_ret = -EIO;
			silent_ms = 14000;
			at_rpc = silent_at_release;
		} else {
			silent_call = i ? "connect" : "validate";
			answers_at = jiffies + 14000;
		}
		assert(dcp_dptx_connect_attached(dcp, 0) == (i == 2 ? -EIO : -ETIMEDOUT));
		assert(dcp->typec_late_answer.open);
		set_hpd_high_ret = 0;
		assert(run_tries() > DPTX_RECONNECT_RETRIES);
		assert(dcp->dptxport[0].connected && !dcp->typec_late_answer.open);
		assert(!service.pending && most_pending <= DPTX_RECONNECT_MAX_PENDING);
	}

	/* An unanswered request must not consume the slots needed for detach. */
	t6020_attachment();
	answers_at = jiffies + 1000000;
	service.pending = DPTX_RECONNECT_MAX_PENDING;
	assert(dcp_dptx_connect_attached(dcp, 0) == -EBUSY);
	assert(run_tries() == DPTX_RECONNECT_RETRIES && !nrpcs);

	/* A retry racing DPMS off or revocation may not bring the tunnel back. */
	for (unsigned int off = 0; off < 2; off++) {
		t6020_attachment();
		validate_ret = -EIO;
		assert(dcp_dptx_connect_attached(dcp, 0) == -EIO && nrpcs == 1);
		validate_ret = 0;
		if (off)
			dcp->typec_crtc_off = true;
		else
			revoke();
		assert(run_tries() == 1 && nrpcs == 1 && !dcp->dptxport[0].connected);
	}
	puts("ok T6020: inline attach, late validate/connect/release, slot limit, DPMS and revoke");
}

int main(void)
{
	t6020_cases();
	connect_cases();
	release_cases();
	fence_cases();
	owed_retry_cases();
	failed_connect_cases();
	late_release_cases();
	sync_slot_cases();
	sync_late_release_cases();
	replacement_cases();
	resume_cases();
	lifetime_cases();
	report_cases();
	compact_cases();
	puts("PASS firmware-27.2 T8132 dcpext deferred connect, revocation, DPMS, release and its fence");
	return 0;
}
'''


def build(tmp, name, sources):
    unit = PRE.replace('/* AFK_TICKET */', define(AFK_H, 'MAX_PENDING_CMDS') + TICKET) + define(sources['dcp'], 'DCP_T8132_ORPHAN_WAIT')
    unit += define(sources['dcp'], 'DPTX_CONNECT_TIMEOUT')
    unit += define(sources['dcp'], 'DPTX_TUNNEL_CONNECT_TIMEOUT')
    unit += define(sources['dcp'], 'DPTX_ALTMODE_CONNECT_TIMEOUT')
    unit += define(sources['dcp'], 'DPTX_RECONNECT_DELAY')
    unit += define(sources['dcp'], 'DPTX_RECONNECT_RETRIES')
    unit += define(sources['dcp'], 'DPTX_RECONNECT_LATE_WINDOW')
    unit += define(sources['dcp'], 'DPTX_RECONNECT_MAX_PENDING')
    unit += define(sources['dcp'], 'DCP_LINKCFG_POLL_MS')
    unit += '#define BIT(n) (1U << (n))\n' + define(sources['dcp'], 'DCP_TYPEC_FW_CONNECTED')
    unit += 'typedef bool apple_dp_tunnel_binding_live_t(void *);\n'
    unit += 'typedef int apple_dp_tunnel_binding_call_t(void *, int (*)(void *), void *);\n'
    unit += re.search(r'^struct afk_compact_fragment \{.*?^\};\n', sources['afk'], re.M | re.S).group(0)
    for src, fn in FUNCTIONS:
        body = function(sources[src], fn)
        body = body.replace('typeof(apple_dp_tunnel_binding_live) *live;',
                            'apple_dp_tunnel_binding_live_t *live;')
        body = body.replace('typeof(apple_dp_tunnel_binding_call) *call;',
                            'apple_dp_tunnel_binding_call_t *call;')
        unit += body
    unit += CASES
    c = Path(tmp) / (name + '.c')
    binary = Path(tmp) / name
    c.write_text(unit)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
                    '-Wno-unused-but-set-variable', '-Wno-sign-compare',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(c), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True)


def main():
    with tempfile.TemporaryDirectory(prefix='t8132-v27-connect-') as tmp:
        for name, edits in MUTATIONS.items():
            sources = dict(SOURCES)
            for src, old, new in edits if isinstance(edits, list) else [edits]:
                assert sources[src].count(old) == 1, 'stale mutation: ' + name
                sources[src] = sources[src].replace(old, new)
            run = build(tmp, name, sources)
            assert run.returncode and 'Assertion' in run.stderr, 'mutation survived: ' + name
            print('PASS negative control:', name)
        run = build(tmp, 'production', SOURCES)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        raise SystemExit(run.returncode)


if __name__ == '__main__':
    main()
