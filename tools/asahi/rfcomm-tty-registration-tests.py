#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise RFCOMM TTY registration failure and final pending-queue cleanup."""

import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
TTY = ROOT / 'net/bluetooth/rfcomm/tty.c'


def extract(text, signature):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    return text[start:end]


HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <assert.h>

#define BT_DBG(...) ((void)0)
#define BT_ERR(...) ((void)0)
#define RFCOMM_TTY_OWNED 1
#define BT_CONNECTED 1
#define BT_CLOSED 9
#define THIS_MODULE NULL
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define ERR_PTR(err) ((void *)(intptr_t)(err))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define WRITE_ONCE(var,val) ((var)=(val))

struct tty_port { int refs, open_wait; };
struct device { int registered; };
struct rfcomm_dev_req { int dev_id, channel; };
struct rfcomm_dlc { struct rfcomm_dev *owner; int refs, state, locked; };
struct pending_queue { int count; };
struct rfcomm_dev {
    struct tty_port port;
    struct rfcomm_dlc *dlc;
    struct device *tty_dev;
    struct pending_queue pending;
    unsigned long status;
    int id, err, list;
    bool freed;
};

static struct rfcomm_dev dev;
static struct rfcomm_dlc dlc;
static struct device tty;
static int rfcomm_tty_driver, rfcomm_dev_lock, dev_attr_address, dev_attr_channel;
static int alloc_error, register_error, attr_error, initial_pending;
static bool preowned, synchronous;
static int closes, purges, unregs, modputs, hangups, registrations, frees;
static unsigned failures, cases;

static void rfcomm_dev_destruct(struct tty_port *port);
static void rfcomm_dev_state_change(struct rfcomm_dlc *d, int err);

static void rfcomm_dlc_lock(struct rfcomm_dlc *d) { assert(!d->locked); d->locked=1; }
static void rfcomm_dlc_unlock(struct rfcomm_dlc *d) { assert(d->locked); d->locked=0; }
static void rfcomm_dlc_put(struct rfcomm_dlc *d) { assert(d->refs>0); d->refs--; }
static void tty_unregister_device(int driver,int id) {
    (void)driver; assert(id==dev.id && tty.registered);
    tty.registered=0; unregs++;
}
static void mutex_lock(int *lock) { assert(!*lock); *lock=1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock=0; }
static void list_del(int *list) { assert(*list && rfcomm_dev_lock); *list=0; }
static void __attribute__((unused)) skb_queue_purge(struct pending_queue *p) {
    assert(!dev.freed && !dev.list && !dev.port.refs);
    p->count=0; purges++;
}
static void kfree(struct rfcomm_dev *d) {
    assert(d==&dev && !d->freed && !d->list && !d->port.refs);
    d->freed=true; frees++;
}
static void module_put(void *module) { (void)module; modputs++; }

static struct rfcomm_dev *__rfcomm_dev_add(struct rfcomm_dev_req *req, struct rfcomm_dlc *d) {
    if (alloc_error) return ERR_PTR(alloc_error);
    /* Real setup initializes one port ref and takes another for registration;
     * the release path can already have consumed the initial reference. */
    dev.id=req->dev_id; dev.dlc=d; dev.pending.count=initial_pending;
    dev.list=1; dev.port.refs=preowned?1:2;
    if (preowned) dev.status=1UL<<RFCOMM_TTY_OWNED;
    d->owner=&dev;
    return &dev;
}
static struct device *tty_port_register_device(struct tty_port *port,int driver,int id,void *parent) {
    (void)driver; (void)parent;
    assert(port==&dev.port && port->refs>0 && !dev.freed && id==dev.id);
    registrations++;
    if (register_error) return ERR_PTR(register_error);
    tty.registered=1; return &tty;
}
static int __attribute__((unused)) rfcomm_dlc_close(struct rfcomm_dlc *d,int reason) {
    /* Both the port and its DLC ref must be live during close. */
    assert(d==&dlc && !reason && d->refs>0 && !dev.freed &&
           dev.port.refs>0 && dev.list && !rfcomm_dev_lock && !d->locked);
    closes++;
    if (synchronous) {
        d->state=BT_CLOSED;
        rfcomm_dev_state_change(d,0);
    }
    return 0;
}
static bool test_and_set_bit(int bit,unsigned long *status) {
    unsigned long mask=1UL<<bit;
    bool old=!!(*status&mask); *status|=mask; return old;
}
static void tty_port_put(struct tty_port *p) {
    assert(p==&dev.port && p->refs>0 && !dev.freed);
    if (!--p->refs) rfcomm_dev_destruct(p);
}
static void rfcomm_reparent_device(struct rfcomm_dev *d) { assert(d==&dev && !d->freed); }
static void dev_set_drvdata(struct device *t,struct rfcomm_dev *d) {
    assert(t==&tty && d==&dev && t->registered);
}
static int device_create_file(struct device *t,int *attr) {
    (void)attr; assert(t==&tty && t->registered); return attr_error;
}
static void wake_up_interruptible(int *wait) { (void)wait; }
static void tty_port_tty_hangup(struct tty_port *p,bool check_clocal) {
    (void)check_clocal; assert(p==&dev.port && p->refs>0 && !dev.freed);
    /* Registration failed: no tty attached, so hangup cannot drop a port ref. */
    assert(!tty.registered); hangups++;
}

__CODE__

#define EXPECT(cond, what) do { if (!(cond)) { \
    fprintf(stderr,"FAIL line %d: %s (case %u err %d preowned %d sync %d pending %d)\n", \
            __LINE__, what, cases, register_error, preowned, synchronous, initial_pending); \
    failures++; } } while (0)

static void reset(void) {
    memset(&dev,0,sizeof(dev)); memset(&dlc,0,sizeof(dlc)); memset(&tty,0,sizeof(tty));
    dlc.refs=1; dlc.state=BT_CONNECTED;
    alloc_error=register_error=attr_error=initial_pending=0;
    preowned=synchronous=false;
    closes=purges=unregs=modputs=hangups=registrations=frees=0;
    cases++;
}
static void failed_registration(int err,bool owned,bool sync,int pending) {
    struct rfcomm_dev_req req={.dev_id=7,.channel=1};
    reset(); register_error=err; preowned=owned; synchronous=sync; initial_pending=pending;
    int ret=rfcomm_dev_add(&req,&dlc);
    EXPECT(ret==err,"registration errno unchanged");
    EXPECT(registrations==1,"registration attempted");
    EXPECT(closes==1,"failed registration must close DLC exactly once");
    EXPECT(dev.freed && frees==1 && modputs==1 && !dev.port.refs,"port freed once");
    EXPECT(!dlc.owner && !dlc.refs,"DLC detached and reference dropped");
    EXPECT(!dev.list && !rfcomm_dev_lock && !dlc.locked,"unlisted and locks released");
    EXPECT(!tty.registered && !unregs,"no unregister for failed registration");
    EXPECT(!dev.pending.count && purges==1,"pending queue purged before final free");
    EXPECT(hangups==(sync?1:0),"synchronous close callback while port alive");
    /* An asynchronous close callback after final detach must be harmless. */
    dlc.state=BT_CLOSED;
    int old_hangups=hangups;
    rfcomm_dev_state_change(&dlc,0);
    EXPECT(hangups==old_hangups,"late callback must not touch freed port");
}
static void success(int pending,bool attrfail) {
    struct rfcomm_dev_req req={.dev_id=7,.channel=1};
    reset(); initial_pending=pending; attr_error=attrfail?-EIO:0;
    int ret=rfcomm_dev_add(&req,&dlc);
    EXPECT(ret==7 && registrations==1 && tty.registered,"successful registration");
    EXPECT(!closes && !dev.freed && dev.port.refs==1 && dlc.owner==&dev,
           "success retains initial ref and open DLC");
    EXPECT(dev.pending.count==pending && !purges,"pending preserved while open");
    tty_port_put(&dev.port);
    EXPECT(dev.freed && frees==1 && modputs==1 && !dev.port.refs,"success cleanup");
    EXPECT(!tty.registered && unregs==1 && !dlc.owner && !dlc.refs,"success unregister/detach");
    EXPECT(!dev.pending.count && purges==1,"final successful-device cleanup purges pending");
}
static void setup_failure(int err) {
    struct rfcomm_dev_req req={.dev_id=7,.channel=1};
    reset(); alloc_error=err;
    EXPECT(rfcomm_dev_add(&req,&dlc)==err,"setup failure errno");
    EXPECT(!dlc.refs && !dlc.owner && !closes && !registrations && !frees &&
           !purges && !modputs && !unregs,"setup failure only drops DLC reference");
}
int main(void) {
    int errors[]={-EIO,-ENOMEM,-EEXIST};
    for (unsigned i=0;i<sizeof(errors)/sizeof(errors[0]);i++)
        for (unsigned owned=0;owned<2;owned++)
            for (unsigned sync=0;sync<2;sync++)
                for (unsigned pending=0;pending<2;pending++)
                    failed_registration(errors[i],owned,sync,pending?4:0);
    for (unsigned pending=0;pending<2;pending++)
        for (unsigned attr=0;attr<2;attr++)
            success(pending?4:0,attr);
    setup_failure(-ENOMEM); setup_failure(-EADDRINUSE);
    printf("%u RFCOMM registration/lifetime cases, %u failed assertions\n",cases,failures);
    return failures!=0;
}
"""


def code(text, mutation):
    functions = [
        extract(text, 'static void rfcomm_dev_destruct(struct tty_port *port)\n{'),
        extract(text, 'static void rfcomm_dev_state_change(struct rfcomm_dlc *dlc, int err)\n{'),
        extract(text, 'static int rfcomm_dev_add(struct rfcomm_dev_req *req, struct rfcomm_dlc *dlc)\n{'),
    ]
    source = '\n'.join(functions)
    if mutation:
        line = {
            'drop-close': '\t\trfcomm_dlc_close(dlc, 0);\n',
            'drop-purge': '\tskb_queue_purge(&dev->pending);\n',
        }[mutation]
        assert source.count(line) == 1, f'mutation target missing: {mutation}'
        source = source.replace(line, '', 1)
    return HARNESS.replace('__CODE__', source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--mutation', choices=['drop-close', 'drop-purge'])
    parser.add_argument('--source', type=Path, default=TTY)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    src = args.out / 'rfcomm-tty-registration.c'
    exe = args.out / 'rfcomm-tty-registration'
    src.write_text(code(args.source.read_text(), args.mutation))
    subprocess.run(['cc','-std=gnu11','-O2','-Wall','-Wextra','-Werror',
                    '-fsanitize=undefined','-fno-sanitize-recover=all',
                    str(src),'-o',str(exe)],check=True)
    return subprocess.run([str(exe)],check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
