/* SPDX-License-Identifier: GPL-2.0-only */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <assert.h>
#include <stddef.h>
#include <pthread.h>
#include <linux/list.h>
#include <linux/bits.h>
#include <asm/barrier.h>
#define bt_dev_dbg(...) ((void)0)
#define bt_dev_err(...) ((void)0)
#define bt_dev_info(...) ((void)0)
#define HCI_DEV_SUSPEND 1
#define HCI_DEV_RESUME 2
enum suspended_state { BT_RUNNING, BT_SUSPEND_DISCONNECT };
#define HCI_UP_INDEX 5
#define dev_dbg(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_info(...) ((void)0)
#define HCI_SETUP 1
#define HCI_AUTO_OFF 2
#define HCI_UNREGISTER 4
#define HCI_MAX_ACL_SIZE 1024
#define HCI_USER_CHANNEL 8
#define HCI_RUNNING 16
#define HCI_UP 32
#define HCI_RFKILLED 64
#define HCI_POWERING_DOWN 128
#define HCI_CMD_DRAIN_WORKQUEUE 256
#define HCI_RESET 12
#define HCI_CMD_TIMEOUT 2
#define HCI_NCMD_TIMEOUT 4
#define HCI_INIT 31
#define HCI_REQ_DONE 3
#define ERESTARTSYS 512
#define HCI_REQ_PEND 1
#define HCI_REQ_CANCELED 2
#define BT_DBG(...) ((void)0)
#define atomic_read(p) (*(p))
static pthread_rwlock_t rcu_readers = PTHREAD_RWLOCK_INITIALIZER;
static bool pause_tx;
static unsigned int inquiry_commands;
static pthread_barrier_t tx_admitted, tx_release;

#define rcu_read_lock() pthread_rwlock_rdlock(&rcu_readers)
#define rcu_read_unlock() pthread_rwlock_unlock(&rcu_readers)

#undef synchronize_rcu
static void synchronize_rcu(void)
{
	if (pause_tx) {
		assert(pthread_rwlock_trywrlock(&rcu_readers) == EBUSY);
		pthread_barrier_wait(&tx_release);
	}
	pthread_rwlock_wrlock(&rcu_readers);
	pthread_rwlock_unlock(&rcu_readers);
}

#define wake_up_interruptible(q) ((void)(q))
#define lockdep_assert_held(p) assert(req_locked)
#define BCM4377_BAR0_SLEEP_CONTROL 0
#define BCM4377_BAR0_SLEEP_CONTROL_QUIESCE 1
#define BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE 0
#define PCI_COMMAND 0x04
#define PCI_COMMAND_MEMORY 0x02
#define U16_MAX UINT16_MAX
#define U32_MAX UINT32_MAX
#define __iomem
#define system_freezable_wq 0
#define HZ 100
#define to_delayed_work(p) container_of(p,struct delayed_work,work)
struct work_struct { int queued; };
struct delayed_work { struct work_struct work; };
typedef struct { unsigned char b[6]; } bdaddr_t;
static const bdaddr_t zero={};
#define BDADDR_ANY (&zero)
static void bacpy(bdaddr_t *a,const bdaddr_t *b) { *a=*b; }
static int bacmp(const bdaddr_t *a,const bdaddr_t *b) { return memcmp(a,b,6); }
struct bcm4377_data;
struct firmware { const unsigned char *data; int size; };
struct sk_buff {
	u16 opcode;
	unsigned int pkt_type;
	void *data;
	unsigned int len;
};
enum {
	PM_SUSPEND_PREPARE, PM_POST_SUSPEND, PM_HIBERNATION_PREPARE, PM_POST_HIBERNATION,
};

struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long action, void *data);
};

struct hci_dev {
	struct notifier_block suspend_notifier;
	bool no_suspend_notifier, ext_adv;
	struct list_head adv_instances;
	struct discovery_state {
		int state, type;
		bool report_invalid_rssi, limited, result_filtering;
		pthread_mutex_t lock;
		u8 (*uuids)[16];
		u16 uuid_count;
		int8_t rssi;
	} discovery;
	struct {
		unsigned int cmd_tx, acl_tx, sco_tx, err_tx, byte_tx;
	} stat;
	int id;
	pthread_mutex_t lock, mgmt_pending_lock;
	unsigned char dev_class[3];
	struct bcm4377_data *data;
	unsigned int flags;
	unsigned short acl_mtu, le_mtu;
	void *req_workqueue, *workqueue;
	struct work_struct power_on, cmd_sync_work, cmd_work;
	struct delayed_work cmd_timer, ncmd_timer, power_off;
	int req_lock, cmd_cnt, suspend_state, wake_reason, wake_addr_type;
	bool suspended, scanning_paused, advertising_paused, discovery_paused;
	struct delayed_work le_scan_disable;
	unsigned int discov_interleaved_timeout, le_scan_int_discovery, le_scan_window_discovery;
	int advertising_old_state;
	bdaddr_t wake_addr;
	struct sk_buff *req_skb, *sent_cmd, *req_rsp;
	struct delayed_work *paused_cmd_timer;
	bool cmd_timers_paused;
	struct work_struct error_reset;
	void (*hw_error)(struct hci_dev *h, u8 code);
	u8 hw_error_code;
	int req_status, req_result, req_wait_q;
	struct sk_buff *cmd_q;
	void (*reset)(struct hci_dev *h);
	bdaddr_t setup_addr, public_addr, bdaddr, static_addr;
};

struct ring { bool enabled; u16 ring_id; };
struct pci_dev {
	int irq, dev;
	void *data;
};
struct device { struct pci_dev *pci; };
struct dev_pm_ops {
	void (*complete)(struct device *dev);
	int (*suspend)(struct device *dev);
	int (*resume)(struct device *dev);
	int (*freeze)(struct device *dev);
	int (*thaw)(struct device *dev);
	int (*poweroff)(struct device *dev);
	int (*restore)(struct device *dev);
	int (*resume_noirq)(struct device *dev);
	int (*restore_noirq)(struct device *dev);
};

#define pm_sleep_ptr(fn) (fn)
struct bcm4377_hw { unsigned int id; int (*send_calibration)(struct bcm4377_data*); int (*send_ptb)(struct bcm4377_data*,const struct firmware*); };
struct bcm4377_data {
 struct hci_dev *hdev; struct pci_dev *pdev; struct bcm4377_hw *hw;
	bool wake_armed, quiesced, needs_reset, cal_needed, cal_loaded;
	bool irq_blocked, own_reset, rom_ready, thawing;
	bool powering_off, reset_with_pci_lock, tx_blocked;
	bool transport_suspended, close_pending;
	bool setup_retry_used, setup_retry_pending, setup_retry_blocked;
	bool setup_retry_after_thaw;
	struct delayed_work setup_retry_work;
	bdaddr_t bdaddr;
	char *bar0, *bar2;
	pthread_mutex_t resume_lock;
	uint64_t resume_epoch, resume_pending;
	bool resume_armed, resume_blocked, resume_powered;
	uint64_t dma_window_base;
	bool resume_guarded, resume_recovering, power_lost;
	struct work_struct resume_work, power_lost_work;
	struct ring control_h2d_ring;
 struct ring acl_d2h_ring,acl_h2d_ring,sco_d2h_ring,sco_h2d_ring,hci_d2h_ring,hci_h2d_ring,sco_event_ring,sco_ack_ring,hci_acl_event_ring,hci_acl_ack_ring;
};
static int cal_count,ptb_count,reset_count,open_count,queued_count,addr_count,cal_failures,ptb_error,addr_error,reset_error,rings_error,close_error;
static int rebind_count;
static bool pci_device_locked, workqueues_frozen;
static unsigned int ring_open_failures;

static bool missing_blob;
static bool active_callback_pause,active_running;
static pthread_barrier_t active_started,active_release;
static pthread_t active_thread;
static const struct firmware fw={.data=(const unsigned char*)"own PTB"};
static void *hci_get_drvdata(struct hci_dev *h) { return h->data; }
static bool hci_dev_test_flag(struct hci_dev *h,unsigned int flag) { return h->flags&flag; }
static int send_cal(struct bcm4377_data *b) { cal_count++; if(cal_failures) {cal_failures--;return -ETIMEDOUT;} return 0; }
static int send_ptb(struct bcm4377_data *b,const struct firmware *f) { assert(f==&fw);ptb_count++;return ptb_error; }
static const struct firmware *bcm4377_request_blob(struct bcm4377_data *b,const char *suffix) { assert(!strcmp(suffix,"ptb"));return missing_blob?NULL:&fw; }
static void release_firmware(const struct firmware *f) { assert(f==&fw); }
static int bcm4377_check_bdaddr(struct bcm4377_data *b) { return 0; }
static unsigned int rom_cfg_calls;
static int bcm4377_init_cfg(struct bcm4377_data *b) { rom_cfg_calls++; return 0; }
static bool controller_in_rom;
static unsigned int ring_destroys, rom_ring_destroys;

static int bcm4377_hci_set_bdaddr(struct hci_dev *h,const bdaddr_t *a) { addr_count++;if(addr_error)return addr_error;h->bdaddr=*a;return 0; }
static int bcm4377_reset_function(struct bcm4377_data *bcm4377, bool pci_locked);

static int bcm4377_pci_reset(struct bcm4377_data *b)
{
	if (!b->rom_ready && pci_device_locked && !b->reset_with_pci_lock)
		return bcm4377_reset_function(b, false);
	if (!b->rom_ready)
		assert(pci_device_locked == b->reset_with_pci_lock);
	reset_count++;
	if (active_callback_pause) {
		pthread_barrier_wait(&active_started);
		pthread_barrier_wait(&active_release);
	}
	if (reset_error)
		return reset_error;
	b->rom_ready = false;
	controller_in_rom = false;
	b->needs_reset = false;
	return 0;
}

static int bcm4377_hci_open_rings(struct bcm4377_data *b)
{
	open_count++;
	if (ring_open_failures) {
		ring_open_failures--;
		return -EIO;
	}
	return rings_error;
}
static int mod_delayed_work(int wq,struct delayed_work *w,int delay) { w->work.queued=1;return 1; }
static int queue_work(void *wq,struct work_struct *w) { w->queued=1;queued_count++;return 1; }

#define spin_lock_irqsave(l,f) do { (f)=0;pthread_mutex_lock(l); } while(0)
#define spin_unlock_irqrestore(l,f) do { (void)(f);pthread_mutex_unlock(l); } while(0)
static bool req_locked,board_j493=true,allocation_error;
static int submit_error,suspend_error,resume_error,recovery_error,quiesces,unregistered,timer_fences;
static bool old_timeout_at_fence, producer_pause, late_thaw_timeout;
static pthread_barrier_t producer_captured,producer_release;
static pthread_t producer_thread;
static void hci_cmd_timeout(struct work_struct *work);
static struct bcm4377_data *active;
static bool hdev_is_powered(struct hci_dev *h) {return (h->flags&HCI_UP) && !(h->flags&HCI_AUTO_OFF);}
static bool firmware_resume;
static bool pm_resume_via_firmware(void) { return firmware_resume; }

static struct sk_buff *skb_dequeue(struct sk_buff **queue)
{
	struct sk_buff *skb = *queue;

	*queue = NULL;
	return skb;
}

static bool cancel_delayed_work(struct delayed_work *work)
{
	bool pending = work->work.queued;

	work->work.queued = 0;
	return pending;
}

static void queue_delayed_work(void *queue, struct delayed_work *work, int delay)
{
	if (work == &active->hdev->ncmd_timer) {
		assert(queue == active->hdev->workqueue && delay == HCI_NCMD_TIMEOUT);
	} else if (work == &active->hdev->le_scan_disable || work == &active->hdev->power_off) {
		assert(queue == active->hdev->req_workqueue && delay > 0);
	} else {
		assert(queue == active->hdev->workqueue && work == &active->hdev->cmd_timer);
		assert(delay == HCI_CMD_TIMEOUT);
	}
	work->work.queued = 1;
}

static void bcm4377_queue_rebind(struct bcm4377_data *b, const char *why)
{
	assert(b == active && why);
	rebind_count++;
}
static bool of_machine_is_compatible(const char *s) {assert(!strcmp(s,"apple,j493"));return board_j493;}
static void *kmalloc(size_t n,int flags) {return allocation_error?NULL:malloc(n);}
static void kfree(void *p) {free(p);}
#define bt_dev_warn(...) ((void)0)
struct queued {int (*fn)(struct hci_dev*,void*);void (*destroy)(struct hci_dev*,void*,int);void *data;};
static struct queued request;
static void (*after_submit)(struct hci_dev *h);

static int hci_cmd_sync_queue(struct hci_dev *h, int (*fn)(struct hci_dev *, void *),
			      void *data, void (*destroy)(struct hci_dev *, void *, int))
{
	if (producer_pause) {
		pthread_barrier_wait(&producer_captured);
		pthread_barrier_wait(&producer_release);
	}
	if (submit_error)
		return submit_error;
	assert(!request.fn);
	request = (struct queued){ fn, destroy, data };
	h->cmd_sync_work.queued = 1;
	if (after_submit)
		after_submit(h);
	return 0;
}

static int hci_cmd_sync_dequeue(struct hci_dev *h, int (*fn)(struct hci_dev *, void *),
				void *data, void *destroy)
{
	if (!request.fn || (fn && request.fn != fn) || (data && request.data != data))
		return 0;
	if (request.destroy)
		request.destroy(h, request.data, -ECANCELED);
	request = (struct queued){};
	h->cmd_sync_work.queued = 0;
	return 1;
}

static int run_request(struct hci_dev *h)
{
	struct queued r = request;
	int err;

	if (!r.fn)
		return 0;

	request = (struct queued){};
	h->cmd_sync_work.queued = 0;
	req_locked = true;
	err = r.fn(h, r.data);
	if (r.destroy)
		r.destroy(h, r.data, err);
	req_locked = false;
	return err;
}

static void hci_power_on(struct work_struct *work);

static bool pause_cmd_worker;
static pthread_t cmd_worker;
static pthread_barrier_t cmd_sent, publish_timer;

static void flush_work(struct work_struct *w)
{
	if (w == &active->hdev->power_on && w->queued) {
		w->queued = 0;
		hci_power_on(w);
	} else if (w == &active->hdev->cmd_work && pause_cmd_worker) {
		pthread_barrier_wait(&publish_timer);
		assert(!pthread_join(cmd_worker, NULL));
		pause_cmd_worker = false;
	} else if (w == &active->hdev->cmd_sync_work) {
		if (active_running) {
			pthread_barrier_wait(&active_release);
			pthread_join(active_thread, NULL);
			active_running = false;
		} else {
			run_request(active->hdev);
		}
	} else if (w == &active->hdev->cmd_timer.work && late_thaw_timeout &&
		   !active->transport_suspended) {
		late_thaw_timeout = false;
		hci_cmd_timeout(w);
	} else {
		/* A timer still on the timer wheel has no work to flush. */
		if (w == &active->hdev->cmd_timer.work || w == &active->hdev->ncmd_timer.work)
			return;
		/* A flush cannot start the freezable firmware worker. */
		assert(w != &active->power_lost_work || !w->queued || !workqueues_frozen);
		w->queued = 0;
	}
}

static bool cancel_work_sync(struct work_struct *w)
{
	bool pending = w->queued;

	if (w == &active->resume_work && producer_pause) {
		pthread_barrier_wait(&producer_release);
		pthread_join(producer_thread, NULL);
		producer_pause = false;
	}
	w->queued = 0;
	return pending;
}
static void cancel_delayed_work_sync(struct delayed_work *w) {if(w==&active->hdev->cmd_timer){timer_fences++;if(old_timeout_at_fence){old_timeout_at_fence=false;hci_cmd_timeout(&w->work);}}w->work.queued=0;}
static void flush_delayed_work(struct delayed_work *w)
{
	assert(w == &active->hdev->cmd_timer);
	flush_work(&w->work);
	if (cancel_delayed_work(w))
		hci_cmd_timeout(&w->work);
}
#define disable_delayed_work_sync cancel_delayed_work_sync
static struct pci_dev *to_pci_dev(struct device *d) {return d->pci;}
static void *pci_get_drvdata(struct pci_dev *p) {return p->data;}
static int set_powered_sync(struct hci_dev *hdev, void *data);
static int set_link_security_sync(struct hci_dev *hdev, void *data);

static void iowrite32(int val, void *addr)
{
	if (val == BCM4377_BAR0_SLEEP_CONTROL_QUIESCE) {
		if (pause_tx)
			assert(inquiry_commands == 1);
		assert(!request.fn || (!board_j493 && (request.fn == set_powered_sync ||
						       request.fn == set_link_security_sync)));
		assert(!active->resume_work.queued && !active_running);
		quiesces++;
	}
}
static bool fixture_wakeup;
/* Mutations use the snapshot-open notification instead of image creation. */
static bool snapshot_prepare_seen;
static int wake_error, endpoint_suspend_error;
static bool device_may_wakeup(struct device *d) { return fixture_wakeup; }
/* Not a J713 sleep: the radio sleep hooks do nothing, as on every other board. */
static bool apple_radio_sleep_owned(struct device *d) { return false; }
static int apple_radio_sleep_endpoint_prepare(struct device *d,
					      void (*finish)(struct device *))
{
	return 0;
}

static int apple_radio_sleep_endpoint_suspended(struct device *d)
{
	return endpoint_suspend_error;
}

static int apple_radio_sleep_endpoint_resume(struct device *d) { return 0; }
static void apple_radio_sleep_endpoint_resumed(struct device *d, int result) {}
static void pci_save_state(struct pci_dev *p) {}
static int enable_irq_wake(int irq) { return wake_error; }
static void disable_irq_wake(int irq) {}
static u32 rom_stage, rom_rti;
static u16 pci_command = PCI_COMMAND_MEMORY;
static int flr_error;
static unsigned int flr_count, irq_disable_count, irq_enable_count, rom_reads;
static char rom_regs[BCM4377_BAR2_RTI_STATUS + sizeof(u32)];

#define device_lock_assert(d) assert((d) == &active->pdev->dev)
static int pci_irq_vector(struct pci_dev *p, unsigned int index)
{
	assert(p == active->pdev && !index);
	return 1;
}

static void disable_irq(int irq)
{
	assert(irq == 1 && active->irq_blocked && irq_disable_count == irq_enable_count);
	irq_disable_count++;
}

static void enable_irq(int irq)
{
	assert(irq == 1 && irq_disable_count == irq_enable_count + 1);
	irq_enable_count++;
}

static int pci_read_config_word(struct pci_dev *p, int where, u16 *value)
{
	assert(p == active->pdev && where == PCI_COMMAND);
	*value = pci_command;
	return 0;
}

static int pci_read_config_dword(struct pci_dev *p, int where, u32 *value)
{
	/* These controls do not own the Apple radio sleep endpoint. */
	abort();
}

#define panic(...) abort()
static int pcibios_err_to_errno(int err) { return -EIO; }
static void bcm4377_disable_aspm(struct bcm4377_data *b) {}
static struct pci_dev *pci_upstream_bridge(struct pci_dev *p)
{
	assert(p == active->pdev);
	return NULL;
}

static bool pci_dev_trylock(struct pci_dev *p)
{
	assert(p == active->pdev);
	if (pci_device_locked)
		return false;
	pci_device_locked = true;
	return true;
}

static void pci_dev_unlock(struct pci_dev *p)
{
	assert(p == active->pdev && pci_device_locked);
	pci_device_locked = false;
}

static int pci_reset_function_locked(struct pci_dev *p)
{
	assert(p == active->pdev && active->own_reset && active->irq_blocked);
	assert(irq_disable_count == irq_enable_count + 1);
	flr_count++;
	if (flr_error)
		return flr_error;
	rom_stage = 0;
	rom_rti = 0;
	return 0;
}

static void msleep(unsigned int ms) { assert(ms == 100); }
static u32 ioread32(void *addr)
{
	if (addr == rom_regs + BCM4377_BAR2_BOOTSTAGE ||
	    addr == rom_regs + BCM4377_BAR2_RTI_STATUS) {
		assert(active->irq_blocked && irq_disable_count == irq_enable_count + 1);
		assert(rom_cfg_calls > rom_reads / 2);
		rom_reads++;
		return addr == rom_regs + BCM4377_BAR2_BOOTSTAGE ? rom_stage : rom_rti;
	}
	return 0;
}
static int hci_suspend_dev(struct hci_dev *h);
static int hci_resume_dev(struct hci_dev *h);
void hci_pause_cmd_timers(struct hci_dev *h);
void hci_resume_cmd_timers(struct hci_dev *h, bool retained);
static void hci_unregister_dev(struct hci_dev *h) {assert(!request.fn&&!active->resume_work.queued&&!active_running);h->flags|=HCI_UNREGISTER;unregistered++;}
static int __hci_dev_close_sync(struct hci_dev *h);
int hci_dev_close_sync(struct hci_dev *h);
static int hci_dev_open_sync(struct hci_dev *h);
int hci_reset_dev_sync(struct hci_dev *h);

static void atomic_set(int *v,int n) {*v=n;}

static bool close_before_req_lock;
static bool mgmt_powering_down(struct hci_dev *h);
static void hci_req_sync_lock(struct hci_dev *h)
{
	assert(!req_locked);
	req_locked = true;
	/* Run a competing close before handing req_lock to the caller. */
	if (close_before_req_lock) {
		close_before_req_lock = false;
		assert(!hci_dev_close_sync(h));
	}
}

static void (*after_req_unlock)(struct hci_dev *h);

static void hci_req_sync_unlock(struct hci_dev *h)
{
	assert(req_locked);
	req_locked = false;
	if (after_req_unlock) {
		void (*callback)(struct hci_dev *) = after_req_unlock;

		after_req_unlock = NULL;
		callback(h);
	}
}

enum {
	DISCOVERY_STOPPED, DISCOVERY_STARTING, DISCOVERY_FINDING,
	DISCOVERY_RESOLVING, DISCOVERY_STOPPING,
};

bool hci_discovery_active(struct hci_dev *hdev);
static int hci_pause_discovery_sync(struct hci_dev *hdev);

static int hci_suspend_sync(struct hci_dev *h)
{
	if (!suspend_error) {
		h->suspended = true;
		h->suspend_state = BT_SUSPEND_DISCONNECT;
		h->scanning_paused = true;
		h->advertising_paused = true;
		h->advertising_old_state = 1;
		hci_pause_discovery_sync(h);
	}
	return suspend_error;
}
static int hci_resume_sync(struct hci_dev *h);
static void hci_clear_wake_reason(struct hci_dev *h) {}
static void (*suspend_command)(struct hci_dev *h);
static void mgmt_suspending(struct hci_dev *h, int state)
{
	if (suspend_command)
		suspend_command(h);
}
static void mgmt_resuming(struct hci_dev *h,int reason,bdaddr_t *addr,int type) {}
static void hci_sock_dev_event(struct hci_dev *h,int event) {}

static bool test_bit(int bit,unsigned int *flags) {return *flags&(1U<<bit);}

#define HCI_QUIRK_NO_SUSPEND_NOTIFIER 1
#define NOTIFY_DONE 0
#define hci_dev_hold(h) ((void)(h))
#define hci_dev_put(h) ((void)(h))
#define dev_err_probe(dev, err, ...) ((void)(dev), (err))
#define bcm4377_setup_rti(b) 0
#define hci_register_dev(h) hci_register_suspend_notifier(h)
#define hci_dev_lock(h) pthread_mutex_lock(&(h)->lock)
#define hci_dev_unlock(h) pthread_mutex_unlock(&(h)->lock)
#define hci_dev_set_flag(h, flag) ((h)->flags |= (flag))
#define hci_dev_clear_flag(h, flag) ((h)->flags &= ~(flag))
#define HCI_POWER_RESET 512
#define HCI_MGMT 1024
#define HCI_AUTH 27
#define HCI_LINK_SECURITY BIT(26)
#define HCI_BREDR_ENABLED BIT(25)
static bool lmp_bredr_capable(struct hci_dev *h)
{
	return true;
}

#define hci_dev_change_flag(h, flag) ((h)->flags ^= (flag))

static void hci_set_quirk(struct hci_dev *h, int quirk)
{
	assert(quirk == HCI_QUIRK_NO_SUSPEND_NOTIFIER);
	h->no_suspend_notifier = true;
}

static bool hci_test_quirk(struct hci_dev *h, int quirk)
{
	return quirk == HCI_QUIRK_NO_SUSPEND_NOTIFIER && h->no_suspend_notifier;
}

static struct notifier_block *registered_notifier;

static int register_pm_notifier(struct notifier_block *nb)
{
	assert(!registered_notifier);
	registered_notifier = nb;
	return 0;
}


static void mgmt_discovering(struct hci_dev *h, int state) {}
void hci_discovery_set_state(struct hci_dev *h, int state);

int hci_start_discovery_sync(struct hci_dev *h);

/* Single management socket and pending-command list. */
struct sock {
	unsigned int replies;
	int status;
	bool powered;
};

struct mgmt_mode {
	u8 val;
};

struct mgmt_pending_cmd {
	int (*cmd_complete)(struct mgmt_pending_cmd *cmd, u8 status);
	struct hci_dev *hdev;
	struct sock *sk;
	void *param;
	u16 opcode;
};

struct cmd_lookup {
	struct sock *sk;
	struct hci_dev *hdev;
	u8 mgmt_status;
};

enum {
	MGMT_OP_SET_POWERED = 1,
	MGMT_OP_START_DISCOVERY,
	MGMT_OP_START_LIMITED_DISCOVERY,
	MGMT_OP_START_SERVICE_DISCOVERY,
	MGMT_OP_SET_LINK_SECURITY,
};

#define mutex_lock pthread_mutex_lock
#define mutex_unlock pthread_mutex_unlock
#define hci_cmd_sync_submit hci_cmd_sync_queue
#define restart_le_actions(h) ((void)(h))
#define hci_update_passive_scan(h) ((void)(h))
static int new_settings(struct hci_dev *h, struct sock *skip)
{
	return 0;
}
#define sock_hold(sk) ((void)(sk))
#define sock_put(sk) ((void)(sk))
#define mgmt_limited_event(...) ((void)0)
#define ext_info_changed(...) ((void)0)

/* MGMT STATUS MAPPING */
static struct mgmt_pending_cmd *pending;

static struct mgmt_pending_cmd *pending_find(u16 opcode, struct hci_dev *h)
{
	return pending && pending->opcode == opcode ? pending : NULL;
}

static struct mgmt_pending_cmd *mgmt_pending_add(struct sock *sk, u16 opcode,
						 struct hci_dev *h, void *param, u16 len)
{
	assert(!pending && (len == 1 || opcode == MGMT_OP_START_SERVICE_DISCOVERY));
	pending = calloc(1, sizeof(*pending) + len);
	assert(pending);
	pending->hdev = h;
	pending->sk = sk;
	pending->opcode = opcode;
	pending->param = memcpy(pending + 1, param, len);
	return pending;
}

static bool __mgmt_pending_listed(struct hci_dev *h, struct mgmt_pending_cmd *cmd)
{
	return cmd && cmd == pending;
}

static bool mgmt_pending_valid(struct hci_dev *h, struct mgmt_pending_cmd *cmd)
{
	if (!__mgmt_pending_listed(h, cmd))
		return false;
	pending = NULL;
	return true;
}

static void mgmt_pending_remove(struct mgmt_pending_cmd *cmd)
{
	assert(cmd == pending);
	pending = NULL;
	free(cmd);
}

#define mgmt_pending_free free

static void mgmt_pending_foreach(u16 opcode, struct hci_dev *h, bool remove,
				 void (*cb)(struct mgmt_pending_cmd *, void *), void *data)
{
	struct mgmt_pending_cmd *cmd = pending;

	if (cmd && (!opcode || opcode == cmd->opcode)) {
		if (remove)
			pending = NULL;
		cb(cmd, data);
		if (remove)
			free(cmd);
	}
}

static int send_settings_rsp(struct sock *sk, u16 opcode, struct hci_dev *h)
{
	assert(opcode == MGMT_OP_SET_POWERED || opcode == MGMT_OP_SET_LINK_SECURITY);
	sk->replies++;
	sk->powered = hdev_is_powered(h);
	sk->status = 0;
	return 0;
}

static int mgmt_cmd_status(struct sock *sk, int id, u16 opcode, int status)
{
	assert(opcode == MGMT_OP_SET_POWERED || opcode == MGMT_OP_SET_LINK_SECURITY);
	sk->replies++;
	sk->status = status;
	return 0;
}

/* Model a controller with BR/EDR inquiry and optional extended advertising. */
enum {
	DISCOV_TYPE_BREDR = 1, DISCOV_TYPE_LE = 6, DISCOV_TYPE_INTERLEAVED = 7,
	HCI_COMMAND_PKT = 1, HCI_ACLDATA_PKT, HCI_SCODATA_PKT,
	HCI_ISCAN = 16, HCI_PSCAN, HCI_INQUIRY,
	HCI_OP_INQUIRY = 0x0401,
	HCI_OP_WRITE_AUTH_ENABLE = 0x0c20,
	HCI_OP_LE_SET_RANDOM_ADDR = 0x2005,
	HCI_OP_LE_SET_SCAN_PARAM = 0x200b,
	HCI_OP_LE_SET_SCAN_ENABLE = 0x200c,
	HCI_OP_LE_SET_EXT_ADV_ENABLE = 0x2039,
	HCI_OP_LE_CLEAR_ADV_SETS = 0x203d,
};

struct mgmt_cp_start_discovery {
	u8 type;
};

struct mgmt_cp_start_service_discovery {
	u8 type;
	int8_t rssi;
	u16 uuid_count;
	u8 uuids[][16];
};

#define __le16_to_cpu le16toh
#define spin_lock pthread_mutex_lock
#define spin_unlock pthread_mutex_unlock

static void *kmemdup(const void *src, size_t len, int flags)
{
	void *dst = malloc(len);

	return dst ? memcpy(dst, src, len) : NULL;
}

struct hci_cp_inquiry {
	u8 lap[3], length, num_rsp;
};

struct hci_cp_le_set_ext_adv_enable {
	u8 enable, num_of_sets, data[];
};

struct hci_cp_ext_adv_set {
	u8 handle, duration[2], max_events;
};

struct adv_info {
	struct list_head list;
	u8 instance, handle;
	bool enabled, timeout;
};

static int power_off_error;
static unsigned int random_addresses, scan_params, scan_enables;
static unsigned int rom_commands, disable_commands, clear_commands;

#define HCI_OP_NOP 0
#define HCI_CMD_PENDING BIT(14)
#define HCI_PERIODIC_INQ BIT(13)
#define HCI_ERROR_REMOTE_POWER_OFF 0x15
#define DISCOV_BREDR_INQUIRY_LEN 0x08
#define mgmt_pending_listed __mgmt_pending_listed
#define ext_adv_capable(h) ((h)->ext_adv)
#define hci_inquiry_cache_flush(h) ((void)(h))
#define hci_discovery_filter_clear(h) ((void)(h))
#define hci_skb_pkt_type(skb) ((skb)->pkt_type)
#define hci_skb_opcode(skb) ((skb)->opcode)
#define skb_get(skb) (skb)
#define skb_queue_head(head, skb) (*(head) = (skb))
static void atomic_dec(int *count)
{
	--*count;
	if (pause_cmd_worker) {
		pthread_barrier_wait(&cmd_sent);
		pthread_barrier_wait(&publish_timer);
	}
}
#define bcm4377_transfer_ring ring
#define bcm4377_completion_ring ring
#define kfree_skb(skb) ((void)(skb))

static int hci_stop_discovery_sync(struct hci_dev *h)
{
	cancel_delayed_work(&h->le_scan_disable);
	return 0;
}

struct hci_ev_hardware_error { u8 code; };
static int hci_reset_dev(struct hci_dev *h);
static unsigned int index_events;
static int power_on_error;

#define HCI_CONFIG BIT(29)
#define HCI_UNCONFIGURED BIT(28)
#define HCI_AUTO_OFF_TIMEOUT 1
#define HCI_RAW 30
#define mgmt_power_on unsupported_command
#define hci_powered_update_sync unsupported_command
int hci_dev_do_close(struct hci_dev *h);

static void set_bit(int bit, unsigned int *flags)
{
	*flags |= BIT(bit);
}

static void clear_bit(int bit, unsigned int *flags)
{
	*flags &= ~BIT(bit);
}

static void mgmt_set_powered_failed(struct hci_dev *h, int err)
{
	power_on_error = err;
}

static void mgmt_index_added(struct hci_dev *h)
{
	assert(!hci_dev_test_flag(h, HCI_SETUP));
	index_events++;
}

static bool hci_dev_test_and_clear_flag(struct hci_dev *h, unsigned int flag)
{
	bool old = hci_dev_test_flag(h, flag);

	hci_dev_clear_flag(h, flag);
	return old;
}

static struct sk_buff *skb_clone(struct sk_buff *skb, int flags)
{
	return skb;
}

static int hci_disconnect_all_sync(struct hci_dev *h, u8 reason)
{
	assert(reason == HCI_ERROR_REMOTE_POWER_OFF);
	return power_off_error;
}

/* These branches require capabilities or advertising instances absent here. */
static int unsupported_command(struct hci_dev *h, ...)
{
	abort();
}

#define hci_remove_adv_instance unsupported_command
#define hci_write_scan_enable_sync unsupported_command
#define hci_power_on_sync unsupported_command
#define hci_start_interleaved_discovery_sync unsupported_command
/* No passive scan, privacy, or advertising to pause for discovery. */
#define hci_scan_disable_sync(h) 0
#define cancel_interleave_scan(h) ((void)(h))
#define hci_pause_addr_resolution(h) 0
#define hci_resume_advertising_sync(h) ((void)(h))
#define hci_update_passive_scan_sync(h) ((void)(h))
#define HCI_QUIRK_STRICT_DUPLICATE_FILTER 3
#define ADDR_LE_DEV_PUBLIC 0
#define ADDR_LE_DEV_RANDOM 1
#define LE_SCAN_FILTER_DUP_DISABLE 0
#define LE_SCAN_FILTER_DUP_ENABLE 1
#define LE_SCAN_ACTIVE 1
#define LE_SCAN_ENABLE 1

static void mgmt_advertising_removed(struct sock *sk, struct hci_dev *h, u8 instance)
{
	abort();
}

static struct adv_info *hci_find_adv_instance(struct hci_dev *h, u8 instance)
{
	return NULL;
}

#define HCI_QUIRK_SIMULTANEOUS_DISCOVERY 2
#define DISCOV_LE_TIMEOUT 10240
#define msecs_to_jiffies(value) (value)

static bool discovery_type_is_valid(struct hci_dev *h, u8 type, u8 *status)
{
	assert(type == DISCOV_TYPE_BREDR || type == DISCOV_TYPE_LE ||
	       type == DISCOV_TYPE_INTERLEAVED);
	return true;
}

static int mgmt_cmd_complete(struct sock *sk, int id, u16 opcode, u8 status,
			     void *param, u16 len)
{
	assert((opcode == MGMT_OP_START_DISCOVERY || opcode == MGMT_OP_START_SERVICE_DISCOVERY) &&
	       len == 1);
	sk->status = status;
	sk->replies++;
	return 0;
}

static bool hci_dev_test_and_set_flag(struct hci_dev *h, unsigned int flag)
{
	bool set = hci_dev_test_flag(h, flag);

	hci_dev_set_flag(h, flag);
	return set;
}

static void hci_cmd_work(struct work_struct *work);
static int bcm4377_hci_send_frame(struct hci_dev *hdev, struct sk_buff *skb);
#define hci_send_frame bcm4377_hci_send_frame

static unsigned int auth_commands;

/* CONTROL MESSAGES */
static int bcm4377_enqueue(struct bcm4377_data *b, struct ring *ring,
			   void *data, size_t len, bool wait)
{
	u16 opcode;

	if (ring == &b->control_h2d_ring) {
		u8 type = *(u8 *)data;

		assert(wait);
		assert((type == BCM4377_CONTROL_MSG_DESTROY_XFER_RING &&
			len == sizeof(struct bcm4377_destroy_transfer_ring_msg)) ||
		       (type == BCM4377_CONTROL_MSG_DESTROY_COMPLETION_RING &&
			len == sizeof(struct bcm4377_destroy_completion_ring_msg)));
		ring_destroys++;
		if (controller_in_rom) {
			rom_ring_destroys++;
			return -ETIMEDOUT;
		}
		return close_error;
	}
	if (pause_tx) {
		pthread_barrier_wait(&tx_admitted);
		pthread_barrier_wait(&tx_release);
	}
	assert(ring == &b->hci_h2d_ring && !wait && len == sizeof(opcode));
	memcpy(&opcode, data, len);
	if (opcode == 2)
		return 0; /* Second command in the command-credit controls. */
	if (controller_in_rom || b->needs_reset) {
		rom_commands++;
	} else if (opcode == HCI_OP_LE_SET_RANDOM_ADDR) {
		random_addresses++;
	} else if (opcode == HCI_OP_LE_SET_SCAN_PARAM) {
		scan_params++;
	} else if (opcode == HCI_OP_LE_SET_SCAN_ENABLE) {
		scan_enables++;
	} else if (opcode == HCI_OP_WRITE_AUTH_ENABLE) {
		auth_commands++;
	} else if (opcode == HCI_OP_INQUIRY) {
		inquiry_commands++;
	} else if (opcode == HCI_OP_LE_SET_EXT_ADV_ENABLE) {
		disable_commands++;
	} else {
		assert(opcode == HCI_OP_LE_CLEAR_ADV_SETS);
		clear_commands++;
	}
	return 0;
}

void mgmt_auth_enable_complete(struct hci_dev *hdev, u8 status);

static int auth_result;

/* Drive the synchronous request to the selected completion or cancellation. */
struct hci_request {
	struct hci_dev *hdev;
	u16 opcode;
	u32 len;
	const void *param;
};

#define hci_request_init(req, h) ((req)->hdev = (h))
static void hci_cmd_sync_add(struct hci_request *req, u16 opcode, u32 len,
			     const void *param, u8 event, struct sock *sk)
{
	assert(!event && !sk);
	req->opcode = opcode;
	req->len = len;
	req->param = param;
}

static void hci_cmd_sync_complete(struct hci_dev *hdev, u8 result, u16 opcode,
				  struct sk_buff *skb);
void hci_cmd_sync_cancel_sync(struct hci_dev *hdev, int err);
static struct sock *hci_skb_sk(struct sk_buff *skb)
{
	return NULL;
}

static int hci_req_sync_run(struct hci_request *req)
{
	struct hci_dev *h = req->hdev;
	struct sk_buff skb = {
		.pkt_type = HCI_COMMAND_PKT, .opcode = req->opcode,
		.data = &req->opcode, .len = sizeof(req->opcode),
	};
	int result = req->opcode == HCI_OP_WRITE_AUTH_ENABLE ? auth_result : 0;

	assert(req_locked && h->cmd_cnt == 1 && h->req_status == HCI_REQ_PEND);
	h->cmd_q = &skb;
	hci_cmd_work(&h->cmd_work);
	assert(!h->cmd_q);
	if (cancel_delayed_work(&h->cmd_timer)) {
		if (controller_in_rom || h->data->needs_reset) {
			hci_cmd_timeout(&h->cmd_timer.work);
		} else {
			h->cmd_cnt = 1;
			if (req->opcode == HCI_OP_WRITE_AUTH_ENABLE && result >= 0) {
				assert(req->len == 1 && *(const u8 *)req->param == 1);
				if (!result)
					set_bit(HCI_AUTH, &h->flags);
				mgmt_auth_enable_complete(h, result);
			}
			if (result < 0)
				hci_cmd_sync_cancel_sync(h, result);
			else
				hci_cmd_sync_complete(h, result, req->opcode, NULL);
		}
	}
	h->req_skb = NULL;
	h->sent_cmd = NULL;
	hci_dev_clear_flag(h, HCI_CMD_PENDING);
	return 0;
}

static int wait_event_interruptible_timeout(int q, bool condition, int delay)
{
	assert(delay == HCI_CMD_TIMEOUT);
	return condition;
}

int __hci_cmd_sync_result(struct hci_dev *hdev, u16 opcode, u32 len,
			  const void *param, u32 timeout);
int bt_to_errno(u16 code);

static int __hci_cmd_sync_status(struct hci_dev *h, u16 opcode, u8 len,
				 const void *param, int timeout)
{
	int result = __hci_cmd_sync_result(h, opcode, len, param, timeout);

	return result > 0 ? -bt_to_errno(result) : result;
}

static int __hci_cmd_sync_status_sk(struct hci_dev *h, u16 opcode, u8 len,
				    const void *param, u8 event, int timeout,
				    struct sock *sk)
{
	assert(!event && !sk);
	return __hci_cmd_sync_status(h, opcode, len, param, timeout);
}

static int hci_update_random_address_sync(struct hci_dev *h, bool privacy, bool rpa, u8 *type)
{
	assert(privacy && !rpa);
	*type = ADDR_LE_DEV_RANDOM;
	return __hci_cmd_sync_status(h, HCI_OP_LE_SET_RANDOM_ADDR, 0, NULL, HCI_CMD_TIMEOUT);
}

static int hci_le_set_scan_param_sync(struct hci_dev *h, u8 type, u16 interval,
				      u16 window, u8 addr, u8 policy)
{
	assert(type == LE_SCAN_ACTIVE && addr == ADDR_LE_DEV_RANDOM);
	return __hci_cmd_sync_status(h, HCI_OP_LE_SET_SCAN_PARAM, 0, NULL, HCI_CMD_TIMEOUT);
}

static int hci_le_set_scan_enable_sync(struct hci_dev *h, u8 enable, u8 filter)
{
	assert(enable == LE_SCAN_ENABLE && filter == LE_SCAN_FILTER_DUP_ENABLE);
	return __hci_cmd_sync_status(h, HCI_OP_LE_SET_SCAN_ENABLE, 0, NULL, HCI_CMD_TIMEOUT);
}

static bool scan_use_rpa(struct hci_dev *h)
{
	return false;
}

static bool hci_is_adv_monitoring(struct hci_dev *h)
{
	return false;
}

static bool ll_privacy_capable(struct hci_dev *h)
{
	return false;
}
