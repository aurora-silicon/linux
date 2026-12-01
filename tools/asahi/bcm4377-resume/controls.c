// SPDX-License-Identifier: GPL-2.0-only
static bool timeout_during_resume;
static bool requeue_during_thaw;
static unsigned int hci_resumes;
static int powered_update_error;
static struct sock mgmt_client;
static bool request_during_close;

static void request_power_off(struct hci_dev *h)
{
	struct mgmt_mode off = { .val = 0 };

	assert(!set_powered(&mgmt_client, h, &off, sizeof(off)));
}

static void request_controller_command(struct hci_dev *h, bool power_off)
{
	struct mgmt_cp_start_discovery cp = { .type = DISCOV_TYPE_BREDR };

	if (power_off)
		request_power_off(h);
	else
		assert(!start_discovery(&mgmt_client, h, &cp, sizeof(cp)));
	assert(pending && request.fn);
}

static u8 discovery_type;

static void try_discovery(struct hci_dev *h)
{
	struct mgmt_cp_start_discovery cp = { .type = discovery_type };
	unsigned int replies = mgmt_client.replies;

	assert(!start_discovery(&mgmt_client, h, &cp, sizeof(cp)));
	assert(request.fn && pending);
	assert(run_request(h) == (h->suspended ? -EBUSY : 0));
	assert(!pending && mgmt_client.replies == replies + 1);
	if (h->suspended) {
		assert(mgmt_client.status == MGMT_STATUS_BUSY);
		assert(h->discovery.state == DISCOVERY_STOPPED && !h->le_scan_disable.work.queued);
		assert(!random_addresses && !scan_params && !scan_enables);
	} else {
		assert(!mgmt_client.status);
		assert(h->discovery.state == DISCOVERY_FINDING && h->le_scan_disable.work.queued);
		assert(random_addresses == 1 && scan_params == 1 && scan_enables == 1);
	}
}

static void try_discovery_after_reopen(struct hci_dev *h)
{
	assert(!h->data->tx_blocked && h->suspended);
	try_discovery(h);
}

static void reject_queued_start(struct hci_dev *h)
{
	assert(h->suspended && run_request(h) == -EBUSY);
	assert(!pending && mgmt_client.replies == 1 && mgmt_client.status == MGMT_STATUS_BUSY);
	assert(!scan_enables && !h->le_scan_disable.work.queued);
}

static bool service_discovery;

static int submit_discovery(struct hci_dev *h)
{
	struct mgmt_cp_start_service_discovery service = { .type = discovery_type };
	struct mgmt_cp_start_discovery cp = { .type = discovery_type };

	if (service_discovery)
		return start_service_discovery(&mgmt_client, h, &service, sizeof(service));
	return start_discovery(&mgmt_client, h, &cp, sizeof(cp));
}

static void *finish_discovery(void *arg)
{
	struct hci_dev *h = arg;

	/* The submitter still holds the device lock. */
	assert(pthread_mutex_trylock(&h->lock) == EBUSY);
	assert(run_request(h) == -EBUSY);
	return NULL;
}

static void finish_during_submit(struct hci_dev *h)
{
	pthread_t worker;

	assert(!pthread_create(&worker, NULL, finish_discovery, h));
	assert(!pthread_join(worker, NULL));
}

static void start_before_hci_resume(struct hci_dev *h)
{
	assert(!h->data->tx_blocked && h->suspended);
	submit_error = -ENOMEM;
	assert(submit_discovery(h) == -ENOMEM);
	assert(!pending && !request.fn && h->discovery.state == DISCOVERY_STOPPED);
	submit_error = 0;
	after_submit = finish_during_submit;
	assert(!submit_discovery(h));
	after_submit = NULL;
	assert(!pending && !request.fn && h->discovery.state == DISCOVERY_STOPPED);
	assert(mgmt_client.replies == 1 && mgmt_client.status == MGMT_STATUS_BUSY);
	assert(!scan_enables && !inquiry_commands && !h->le_scan_disable.work.queued);
}

static void hand_off_setup_retry(struct bcm4377_data *b)
{
	assert(b->setup_retry_work.work.queued);
	b->setup_retry_work.work.queued = 0;
	bcm4377_setup_retry_work(&b->setup_retry_work.work);
	assert(b->hdev->power_on.queued && !b->setup_retry_pending);
}

static void post_sleep(unsigned long action)
{
	if (registered_notifier)
		registered_notifier->notifier_call(registered_notifier, action, NULL);
}

static void queue_thaw_command(struct hci_dev *h)
{
	static struct sk_buff first = { .opcode = 1 };
	static struct sk_buff second = {
		.pkt_type = HCI_COMMAND_PKT, .opcode = 2,
		.data = &second.opcode, .len = sizeof(second.opcode),
	};

	/* The first waiter expired. The next command is waiting for credit. */
	h->req_skb = &first;
	h->req_status = HCI_REQ_PEND;
	h->cmd_cnt = 0;
	h->cmd_q = &second;
	hci_cmd_work(&h->cmd_work);
	assert(h->cmd_q == &second && !h->cmd_timer.work.queued);

	hci_cmd_timeout(&h->cmd_timer.work);
	assert(h->req_status == HCI_REQ_CANCELED && h->req_result == ETIMEDOUT);
	assert(h->cmd_work.queued && h->cmd_cnt == 1);
	h->req_status = 0;
}

static int hci_resume_sync(struct hci_dev *h)
{
	hci_resumes++;
	h->suspended = false;
	h->suspend_state = BT_RUNNING;
	h->scanning_paused = false;
	h->advertising_paused = false;
	h->advertising_old_state = 0;
	hci_resume_discovery_sync(h);
	if (timeout_during_resume)
		hci_cmd_timeout(&h->cmd_timer.work);
	if (requeue_during_thaw)
		queue_thaw_command(h);
	return resume_error;
}

static int __hci_dev_close_sync(struct hci_dev *h)
{
	bool managed = (h->flags & HCI_MGMT) && !(h->flags & (HCI_AUTO_OFF | HCI_USER_CHANNEL));

	assert(req_locked);
	cancel_delayed_work(&h->power_off);
	if (!(h->flags & HCI_UP))
		return 0;

	h->flags &= ~(HCI_UP | HCI_AUTO_OFF | HCI_RUNNING);
	if (request_during_close) {
		request_during_close = false;
		request_power_off(h);
	}
	if (managed) {
		hci_dev_lock(h);
		__mgmt_power_off(h);
		hci_dev_unlock(h);
	}
	return bcm4377_hci_close(h);
}

static int hci_dev_open_sync(struct hci_dev *h)
{
	int ret;

	assert(req_locked);
	h->cmd_cnt = 1;
	ret = bcm4377_hci_open(h);
	if (hci_dev_test_flag(h, HCI_SETUP)) {
		if (ret)
			return -EIO;
		ret = bcm4377_hci_setup(h);
		if (ret)
			return ret;
		h->bdaddr = h->setup_addr;
	}
	if (!ret)
		ret = bcm4377_hci_post_init(h);
	if (!ret)
		h->flags |= HCI_UP | HCI_RUNNING;
	return ret ?: powered_update_error;
}

static void deliver_work(struct bcm4377_data *b) {if(b->resume_work.queued){b->resume_work.queued=0;bcm4377_resume_recovery_work(&b->resume_work);}}
static void resume_cycle(struct device *dev) {assert(!bcm4377_suspend(dev));assert(!bcm4377_resume(dev));}
static void recover(struct bcm4377_data *b) {hci_cmd_timeout(&b->hdev->cmd_timer.work);deliver_work(b);run_request(b->hdev);}
static void *active_callback(void *data) {run_request(data);return NULL;}
static void *producer(void *data) {deliver_work(data);return NULL;}
static void pause_producer(struct bcm4377_data *b) {bcm4377_hci_timeout(b->hdev);producer_pause=true;pthread_barrier_init(&producer_captured,NULL,2);pthread_barrier_init(&producer_release,NULL,2);pthread_create(&producer_thread,NULL,producer,b);pthread_barrier_wait(&producer_captured);}

static void create_snapshot(struct device *dev)
{
	workqueues_frozen = true;
	assert(!bcm4377_ops.freeze(dev));
	hibernation_image_pending = true;
	assert(!bcm4377_ops.thaw(dev));
	bcm4377_ops.complete(dev);
}

static void abort_poweroff(struct device *dev, bool noirq)
{
	pci_device_locked = true;
	assert(!bcm4377_ops.poweroff(dev));
	if (noirq)
		assert(!bcm4377_ops.restore_noirq(dev));
	assert(!bcm4377_ops.restore(dev));
	pci_device_locked = false;
	bcm4377_ops.complete(dev);
}

static void restore_image(struct device *dev)
{
	workqueues_frozen = true;
	pci_device_locked = true;
	assert(!bcm4377_ops.freeze(dev));
	hibernation_image_restored = true;
	assert(!bcm4377_ops.restore_noirq(dev));
	assert(!bcm4377_ops.restore(dev));
	hibernation_image_restored = false;
	pci_device_locked = false;
	bcm4377_ops.complete(dev);
}

static void run_firmware_worker(struct bcm4377_data *b)
{
	assert(b->power_lost_work.queued);
	workqueues_frozen = false;
	b->power_lost_work.queued = 0;
	bcm4377_power_lost_work(&b->power_lost_work);
}

static void assert_hci_running_state(struct hci_dev *h)
{
	assert(!h->suspended && h->suspend_state == BT_RUNNING);
	assert(!h->scanning_paused && !h->advertising_paused);
	assert(!h->advertising_old_state && !h->discovery_paused);
}

static int send_inquiry(struct hci_dev *h)
{
	u16 opcode = HCI_OP_INQUIRY;
	struct sk_buff skb = {
		.pkt_type = HCI_COMMAND_PKT,
		.data = &opcode,
		.len = sizeof(opcode),
	};

	return bcm4377_hci_send_frame(h, &skb);
}

static void *send_before_suspend(void *arg)
{
	assert(!send_inquiry(arg));
	return NULL;
}

static void test_transport_drain(struct device *dev, struct hci_dev *h, bool image)
{
	pthread_t sender;

	board_j493 = false;
	h->reset = bcm4377_hci_reset;
	h->discovery.state = DISCOVERY_STOPPED;
	workqueues_frozen = true;
	pci_device_locked = true;
	pause_tx = true;
	pthread_barrier_init(&tx_admitted, NULL, 2);
	pthread_barrier_init(&tx_release, NULL, 2);
	assert(!pthread_create(&sender, NULL, send_before_suspend, h));
	pthread_barrier_wait(&tx_admitted);
	/* The sender is inside enqueue. Suspend must drain it before QUIESCE. */
	assert(!(image ? bcm4377_ops.freeze(dev) : bcm4377_ops.suspend(dev)));
	assert(inquiry_commands == 1);
	assert(!pthread_join(sender, NULL));
	pause_tx = false;
	pthread_barrier_destroy(&tx_release);
	pthread_barrier_destroy(&tx_admitted);

	controller_in_rom = true;
	firmware_resume = !image;
	hibernation_image_restored = image;
	assert(send_inquiry(h) == -EBUSY);
	assert(!(image ? bcm4377_ops.restore_noirq(dev) : bcm4377_ops.resume_noirq(dev)));
	assert(send_inquiry(h) == -EBUSY);
	assert(!(image ? bcm4377_ops.restore(dev) : bcm4377_ops.resume(dev)));
	assert(send_inquiry(h) == -EBUSY);
	pci_device_locked = false;
	run_firmware_worker(h->data);
	assert(!send_inquiry(h) && inquiry_commands == 2);
	assert(!rom_commands && !h->cmd_timer.work.queued && !rebind_count);
}

enum close_schedule {
	AUTO_OFF_BEFORE_RESUME,
	SET_POWERED_OFF_BEFORE_RESUME,
	AUTO_OFF_RETAINED,
	AUTO_OFF_AFTER_RESUME,
};

static void test_sleep_close(struct device *dev, struct hci_dev *h, bool image,
			     enum close_schedule schedule)
{
	bool retained = schedule == AUTO_OFF_RETAINED;
	bool auto_off = schedule != SET_POWERED_OFF_BEFORE_RESUME;
	bool after_resume = schedule == AUTO_OFF_AFTER_RESUME;
	struct bcm4377_data *b = h->data;

	board_j493 = false;
	h->flags |= HCI_MGMT;
	h->reset = bcm4377_hci_reset;
	h->discovery.state = DISCOVERY_STOPPED;
	if (auto_off) {
		h->flags |= HCI_AUTO_OFF;
		queue_delayed_work(h->req_workqueue, &h->power_off, HCI_AUTO_OFF_TIMEOUT);
	} else {
		request_power_off(h);
	}
	workqueues_frozen = true;
	pci_device_locked = true;
	fixture_wakeup = retained && !image;
	assert(!(image ? bcm4377_ops.freeze(dev) : bcm4377_ops.suspend(dev)));
	controller_in_rom = !retained;
	hibernation_image_restored = image && !retained;
	firmware_resume = !image && !retained;
	assert(!(image ? bcm4377_ops.restore_noirq(dev) : bcm4377_ops.resume_noirq(dev)));
	if (after_resume)
		assert(!(image ? bcm4377_ops.restore(dev) : bcm4377_ops.resume(dev)));
	if (auto_off) {
		assert(h->power_off.work.queued);
		h->power_off.work.queued = false;
		hci_power_off(&h->power_off.work);
	} else {
		assert(!run_request(h));
	}
	assert(!(h->flags & HCI_UP) && !ring_destroys);
	if (!after_resume) {
		assert(hci_dev_do_open(h) < 0 && !open_count && !reset_count);
		assert(!(image ? bcm4377_ops.restore(dev) : bcm4377_ops.resume(dev)));
	}
	pci_device_locked = false;
	if (!retained)
		run_firmware_worker(b);
	assert(!(h->flags & HCI_UP) && !b->close_pending);
	assert(ring_destroys == (retained ? 10 : 0));
	assert(!hci_dev_do_open(h) && !send_inquiry(h));
	assert(reset_count == !retained && inquiry_commands == 1);
	assert(!rom_ring_destroys && !rom_commands && !h->cmd_timer.work.queued && !rebind_count);
}

static void *run_cmd_worker(void *arg)
{
	struct hci_dev *h = arg;

	hci_cmd_work(&h->cmd_work);
	return NULL;
}

enum command_schedule {
	RUN_DURING_SLEEP,
	RUN_BEFORE_SLEEP,
	ARM_TIMER_DURING_SUSPEND,
	RUN_AFTER_WAKE,
};

static void test_command_sleep(struct device *dev, struct hci_dev *h, bool image,
			       bool cold, enum command_schedule schedule)
{
	struct mgmt_mode on = { .val = 1 };
	struct sk_buff skb = {
		.opcode = HCI_OP_WRITE_AUTH_ENABLE, .pkt_type = HCI_COMMAND_PKT,
		.data = &skb.opcode, .len = sizeof(skb.opcode),
	};
	struct sock retry = {};

	board_j493 = false;
	h->reset = bcm4377_hci_reset;
	h->flags |= HCI_MGMT | HCI_BREDR_ENABLED;
	h->discovery.state = DISCOVERY_STOPPED;
	fixture_wakeup = !cold;
	if (schedule == ARM_TIMER_DURING_SUSPEND) {
		/* Stop the worker after transport acceptance, before timer publication. */
		h->cmd_q = &skb;
		pause_cmd_worker = true;
		pthread_barrier_init(&cmd_sent, NULL, 2);
		pthread_barrier_init(&publish_timer, NULL, 2);
		assert(!pthread_create(&cmd_worker, NULL, run_cmd_worker, h));
		pthread_barrier_wait(&cmd_sent);
		assert(auth_commands == 1 && !h->cmd_timer.work.queued);
	} else {
		assert(!set_link_security(&mgmt_client, h, &on, sizeof(on)));
		assert(pending && request.fn && !mgmt_client.replies);
		if (schedule == RUN_BEFORE_SLEEP)
			assert(!run_request(h));
	}

	workqueues_frozen = true;
	pci_device_locked = true;
	assert(!(image ? bcm4377_ops.freeze(dev) : bcm4377_ops.suspend(dev)));
	if (schedule == ARM_TIMER_DURING_SUSPEND) {
		assert(!pause_cmd_worker && !h->cmd_timer.work.queued);
		pthread_barrier_destroy(&cmd_sent);
		pthread_barrier_destroy(&publish_timer);
	} else if (schedule == RUN_DURING_SLEEP) {
		assert(run_request(h) == -EBUSY);
		assert(mgmt_client.status == MGMT_STATUS_BUSY && !auth_commands);
	}

	controller_in_rom = cold;
	firmware_resume = cold && !image;
	hibernation_image_restored = cold && image;
	assert(!(image ? bcm4377_ops.restore_noirq(dev) : bcm4377_ops.resume_noirq(dev)));
	assert(!h->cmd_timer.work.queued);
	if (!image)
		assert(!bcm4377_ops.resume(dev));
	else if (cold)
		assert(!bcm4377_ops.restore(dev));
	else
		assert(!bcm4377_ops.thaw(dev));
	assert(!h->cmd_timer.work.queued);
	pci_device_locked = false;
	if (cold)
		run_firmware_worker(h->data);
	bcm4377_ops.complete(dev);
	workqueues_frozen = false;
	if (schedule == RUN_AFTER_WAKE) {
		if (cold) {
			assert(!request.fn && mgmt_client.status == MGMT_STATUS_NOT_POWERED);
		} else {
			assert(request.fn && !run_request(h));
			assert(!mgmt_client.status);
		}
	}
	assert(!rom_commands && !rebind_count && !pending && !h->suspended);
	if (schedule != ARM_TIMER_DURING_SUSPEND) {
		assert(mgmt_client.replies == 1);
		assert(!set_link_security(&retry, h, &on, sizeof(on)));
		if (request.fn)
			assert(!run_request(h));
		assert(retry.replies == 1 && !retry.status && !pending);
		assert(hci_dev_test_flag(h, HCI_LINK_SECURITY) && auth_commands);
	}
}

static int hci_reset_dev(struct hci_dev *h)
{
	struct hci_ev_hardware_error ev = {};

	assert(h->flags & HCI_UP);
	hci_hardware_error_evt(h, &ev, NULL);
	return 0;
}

static int sleep_ncmd;
static struct sk_buff inquiry = {
	.opcode = HCI_OP_INQUIRY, .pkt_type = HCI_COMMAND_PKT,
	.data = &inquiry.opcode, .len = sizeof(inquiry.opcode),
};

static void submit_after_hci_resume(struct hci_dev *h)
{
	if (h->suspended) {
		after_req_unlock = submit_after_hci_resume;
		return;
	}

	/* A queued request can send as soon as HCI resume releases req_lock. */
	h->req_status = HCI_REQ_PEND;
	h->cmd_q = &inquiry;
	hci_cmd_work(&h->cmd_work);
	assert(h->req_skb && h->cmd_timer.work.queued && !h->cmd_cnt);
}

static void send_before_transport_close(struct hci_dev *h)
{
	h->cmd_q = &inquiry;
	hci_cmd_work(&h->cmd_work);
	assert(!h->cmd_cnt && h->cmd_timer.work.queued);
	if (sleep_ncmd >= 0)
		handle_cmd_cnt_and_timer(h, sleep_ncmd);
}

static void test_sleep_credits(struct device *dev, struct hci_dev *h, int control)
{
	bool cold = control == 150 || control == 151;
	bool image = control == 151;

	sleep_ncmd = control == 148 || control == 152 ? -1 : 0;
	h->discovery.state = DISCOVERY_STOPPED;
	h->reset = NULL;
	board_j493 = false;
	suspend_command = send_before_transport_close;
	fixture_wakeup = !cold;
	workqueues_frozen = true;
	pci_device_locked = true;
	assert(!(image ? bcm4377_ops.freeze(dev) : bcm4377_ops.suspend(dev)));
	if (control >= 152)
		handle_cmd_cnt_and_timer(h, control == 153);
	assert(!h->cmd_timer.work.queued && !h->ncmd_timer.work.queued);
	controller_in_rom = cold;
	firmware_resume = cold && !image;
	hibernation_image_restored = image;
	assert(!(image ? bcm4377_ops.restore_noirq(dev) : bcm4377_ops.resume_noirq(dev)));
	assert(!(image ? bcm4377_ops.restore(dev) : bcm4377_ops.resume(dev)));
	pci_device_locked = false;
	if (cold) {
		/* An old completion can run before the firmware worker. */
		handle_cmd_cnt_and_timer(h, 0);
		assert(!h->cmd_timer.work.queued && !h->ncmd_timer.work.queued);
		run_firmware_worker(h->data);
	}
	bcm4377_ops.complete(dev);
	assert(h->cmd_timer.work.queued == (control == 148));
	assert(h->ncmd_timer.work.queued == (control == 149 || control == 152));
	if (cancel_delayed_work(&h->cmd_timer)) {
		h->cmd_q = &inquiry;
		hci_cmd_work(&h->cmd_work);
		assert(h->cmd_q && !h->cmd_cnt);
		h->cmd_work.queued = false;
		hci_cmd_timeout(&h->cmd_timer.work);
		assert(h->cmd_work.queued);
	}
	if (cancel_delayed_work(&h->ncmd_timer)) {
		hci_ncmd_timeout(&h->ncmd_timer.work);
		assert(h->error_reset.queued);
		h->error_reset.queued = false;
		hci_error_reset(&h->error_reset);
	}
	assert(h->flags & HCI_UP);
	assert(!h->cmd_timers_paused);
	h->cmd_q = &inquiry;
	hci_cmd_work(&h->cmd_work);
	assert(!h->cmd_q && inquiry_commands == 2 && !rom_commands);
}

static void check_link_security_reply(struct hci_dev *h, int result)
{
	struct mgmt_mode on = { .val = 1 };
	struct sock sk = {};

	auth_result = result;
	assert(!set_link_security(&sk, h, &on, sizeof(on)));
	assert(pending && request.fn);
	assert(run_request(h) == result);
	assert(!pending && sk.replies == 1 && sk.status == mgmt_status(result));
}

static void test_link_security_status(struct hci_dev *h)
{
	const int errors[] = { -ECANCELED, -ETIMEDOUT, -EBUSY, -ENOMEM, -ENODATA };

	h->flags |= HCI_MGMT | HCI_BREDR_ENABLED;
	for (int status = 1; status <= 0xff; status++)
		check_link_security_reply(h, status);
	for (size_t i = 0; i < ARRAY_SIZE(errors); i++)
		check_link_security_reply(h, errors[i]);
	check_link_security_reply(h, 0);
}

int main(int argc,char **argv) {
 struct bcm4377_hw hw=bcm4377_hw_variants[BCM4378];struct pci_dev pci={};
	struct bcm4377_data b = { .hw = &hw, .pdev = &pci, .bar2 = rom_regs };
	struct hci_dev h = { .data = &b, .flags = HCI_UP | HCI_RUNNING };
	struct device dev = { .pci = &pci };
	int control = atoi(argv[1]);

	/* Model a binding that finishes after the prepare notification. */
	if (control == 52)
		snapshot_prepare_seen = true;

	INIT_LIST_HEAD(&h.adv_instances);
	h.cmd_cnt = 1;
	h.discovery.type = DISCOV_TYPE_BREDR;
	h.discovery.state = DISCOVERY_FINDING;
	b.hdev = &h;
	active = &b;
	pci.data = &b;
	pthread_mutex_init(&b.resume_lock, NULL);
	pthread_mutex_init(&h.lock, NULL);
	pthread_mutex_init(&h.discovery.lock, NULL);
	pthread_mutex_init(&h.mgmt_pending_lock, NULL);
	if (bcm4377_resume_recovery_supported(&b))
		h.reset = bcm4377_hci_timeout;
 bdaddr_t own={{2,3,4,5,6,7}},setup={{8,9,10,11,12,13}},pub={{14,15,16,17,18,19}};b.bdaddr=own;h.setup_addr=setup;h.public_addr=pub;
	switch (control) {
 case 0: resume_cycle(&dev);recover(&b);assert(reset_count==1&&cal_count==1&&ptb_count==1&&addr_count==1&&!bacmp(&h.bdaddr,&own)&&(h.flags&HCI_UP)&&!b.cal_needed);break;
 case 1: timeout_during_resume=true;resume_cycle(&dev);deliver_work(&b);run_request(&h);assert(reset_count==1);break;
 case 2: resume_cycle(&dev);recover(&b);recover(&b);assert(reset_count==1);break;
 case 3: resume_cycle(&dev);reset_error=-EIO;recover(&b);recover(&b);assert(reset_count==1&&!(h.flags&HCI_UP)&&b.needs_reset);break;
 case 4: resume_cycle(&dev);cal_failures=1;recover(&b);recover(&b);assert(reset_count==1&&cal_count==1&&b.cal_needed&&!(h.flags&HCI_UP));break;
 case 5: resume_cycle(&dev);addr_error=-EIO;recover(&b);assert(reset_count==1&&b.cal_loaded&&b.cal_needed&&!(h.flags&HCI_UP));break;
	case 6:
		recover(&b);
		assert(!reset_count && !request.fn && rebind_count == 1);
		break;
 case 7: h.flags=HCI_RUNNING;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 8: h.flags|=HCI_AUTO_OFF;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 9: h.flags|=HCI_SETUP;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 10: h.flags|=HCI_USER_CHANNEL;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 11: h.flags|=HCI_RFKILLED;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 12: h.flags|=HCI_POWERING_DOWN;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
 case 13: board_j493=false;resume_cycle(&dev);recover(&b);assert(!reset_count);break;
	case 14:
		hw = bcm4377_hw_variants[BCM4377];
		resume_cycle(&dev);
		recover(&b);
		assert(!reset_count);
		break;
	case 15:
		hw = bcm4377_hw_variants[BCM4387];
		resume_cycle(&dev);
		recover(&b);
		assert(!reset_count);
		break;
	case 16:
		hw = bcm4377_hw_variants[BCM4388];
		resume_cycle(&dev);
		recover(&b);
		assert(!reset_count);
		break;
 case 17: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);assert(request.fn);bcm4377_hci_close(&h);run_request(&h);assert(!reset_count);break;
 case 18: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);h.flags&=~HCI_UP;bcm4377_hci_close(&h);h.flags|=HCI_UP;run_request(&h);assert(!reset_count);break;
 case 19: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);h.flags|=HCI_RFKILLED;run_request(&h);assert(!reset_count);break;
 case 20: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);h.flags|=HCI_POWERING_DOWN;run_request(&h);assert(!reset_count);break;
 case 21: resume_cycle(&dev);bcm4377_hci_timeout(&h);assert(!bcm4377_suspend(&dev));assert(!b.resume_work.queued&&!request.fn);assert(!bcm4377_resume(&dev));recover(&b);assert(reset_count==1);break;
 case 22: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);assert(!bcm4377_suspend(&dev));assert(!request.fn);assert(!bcm4377_resume(&dev));recover(&b);assert(reset_count==1);break;
 case 23: resume_cycle(&dev);bcm4377_hci_timeout(&h);bcm4377_hci_unregister_dev(&h);deliver_work(&b);assert(unregistered==1&&!reset_count&&!request.fn);break;
 case 24: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);bcm4377_hci_unregister_dev(&h);assert(unregistered==1&&!reset_count&&!request.fn);break;
 case 25: resume_cycle(&dev);allocation_error=true;recover(&b);allocation_error=false;recover(&b);assert(!reset_count&&!request.fn);break;
 case 26: resume_cycle(&dev);submit_error=-ENODEV;recover(&b);submit_error=0;recover(&b);assert(!reset_count&&!request.fn);break;
	case 27:
		suspend_error = -EBUSY;
		late_thaw_timeout = true;
		assert(bcm4377_suspend(&dev) == -EBUSY);
		assert(!quiesces && !b.resume_powered && !late_thaw_timeout);
		assert(!b.resume_blocked && !rebind_count);
		recover(&b);
		assert(!reset_count && (h.flags & HCI_UP) && rebind_count == 1);
		suspend_error = 0;
		resume_cycle(&dev);
		recover(&b);
		assert(reset_count == 1);
		break;
 case 28: resume_cycle(&dev);recover(&b);resume_cycle(&dev);recover(&b);assert(reset_count==2&&cal_count==2&&addr_count==2);break;
 case 29: h.flags=HCI_SETUP|HCI_AUTO_OFF;cal_failures=1;assert(bcm4377_hci_setup(&h)==-ETIMEDOUT);bcm4377_hci_close(&h);assert(b.setup_retry_pending&&b.setup_retry_work.work.queued);assert(!reset_count&&!b.resume_work.queued);break;
 case 30: resume_cycle(&dev);b.bdaddr=zero;recover(&b);assert(!bacmp(&h.bdaddr,&setup));break;
 case 31: resume_cycle(&dev);b.bdaddr=zero;h.setup_addr=zero;recover(&b);assert(!bacmp(&h.bdaddr,&pub));break;
 case 32: resume_cycle(&dev);missing_blob=true;recover(&b);assert(reset_count==1&&b.cal_needed&&!(h.flags&HCI_UP));break;
 case 33: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);u64 *old=malloc(sizeof(*old));*old=*(u64*)request.data;assert(!bcm4377_suspend(&dev));assert(!bcm4377_resume(&dev));req_locked=true;assert(!bcm4377_resume_recovery_sync(&h,old));req_locked=false;free(old);assert(!reset_count);recover(&b);assert(reset_count==1);break;
 case 34: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);h.flags|=HCI_UNREGISTER;run_request(&h);assert(!reset_count);break;
 case 35: resume_cycle(&dev);pause_producer(&b);bcm4377_hci_close(&h);h.flags|=HCI_UP;pthread_barrier_wait(&producer_release);pthread_join(producer_thread,NULL);producer_pause=false;run_request(&h);assert(!reset_count);break;
 case 36: resume_cycle(&dev);pause_producer(&b);assert(!bcm4377_suspend(&dev));assert(!request.fn&&!b.resume_work.queued&&!reset_count);break;
 case 37: resume_cycle(&dev);pause_producer(&b);bcm4377_hci_unregister_dev(&h);assert(!request.fn&&!b.resume_work.queued&&!reset_count&&unregistered==1);break;
 case 38: resume_cycle(&dev);old_timeout_at_fence=true;assert(!bcm4377_suspend(&dev));assert(!request.fn&&!b.resume_pending&&!b.resume_work.queued);assert(!bcm4377_resume(&dev));recover(&b);assert(reset_count==1&&timer_fences>=2);break;
 case 39: resume_cycle(&dev);assert(!reset_count&&!request.fn&&!cal_count&&!ptb_count);break;
 case 40: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);active_callback_pause=active_running=true;pthread_barrier_init(&active_started,NULL,2);pthread_barrier_init(&active_release,NULL,2);pthread_create(&active_thread,NULL,active_callback,&h);pthread_barrier_wait(&active_started);assert(!request.fn);assert(!bcm4377_suspend(&dev));assert(reset_count==1&&quiesces==2&&!active_running&&!req_locked);break;
 case 41: resume_cycle(&dev);bcm4377_hci_timeout(&h);deliver_work(&b);active_callback_pause=active_running=true;pthread_barrier_init(&active_started,NULL,2);pthread_barrier_init(&active_release,NULL,2);pthread_create(&active_thread,NULL,active_callback,&h);pthread_barrier_wait(&active_started);bcm4377_hci_unregister_dev(&h);assert(reset_count==1&&unregistered==1&&!active_running&&!req_locked);break;
	case 42:
		fixture_wakeup = true;
		resume_cycle(&dev);
		assert(!quiesces && !b.wake_armed && !b.quiesced);
		recover(&b);
		assert(reset_count == 1);
		break;
	case 43:
		resume_cycle(&dev);
		assert(quiesces == 1 && !b.quiesced && !b.wake_armed);
		break;
	case 44:
		resume_cycle(&dev);
		recover(&b);
		recover(&b);
		assert(reset_count == 1 && !rebind_count && b.resume_guarded);
		h.flags &= ~HCI_UP;
		bcm4377_hci_close(&h);
		h.flags |= HCI_UP;
		recover(&b);
		assert(reset_count == 1 && rebind_count == 1);
		break;
	case 45:
		resume_cycle(&dev);
		bcm4377_hci_timeout(&h);
		deliver_work(&b);
		h.flags &= ~HCI_UP;
		bcm4377_hci_close(&h);
		h.flags |= HCI_UP;
		run_request(&h);
		assert(!reset_count && !b.resume_guarded);
		recover(&b);
		assert(rebind_count == 1);
		break;
	case 46:
		firmware_resume = true;
		resume_cycle(&dev);
		assert(b.needs_reset && b.rom_ready && !b.irq_blocked && !b.quiesced);
		assert(b.power_lost_work.queued && !hci_resumes && !flr_count);
		assert(rom_reads == 2 && rom_cfg_calls == 1);
		assert(irq_disable_count == 1 && irq_enable_count == 1);
		break;
	case 47:
		/* Hibernation restore with the CONFIG_SUSPEND=n firmware stub. */
		hibernation_image_restored = true;
		rom_stage = 2;
		rom_rti = 2;
		assert(!bcm4377_suspend(&dev));
		assert(!bcm4377_restore(&dev));
		assert(b.needs_reset && b.rom_ready && !b.irq_blocked && !b.own_reset);
		assert(b.power_lost_work.queued && !hci_resumes && flr_count == 1);
		assert(rom_reads == 4 && rom_cfg_calls == 2 && !rom_stage && !rom_rti);
		assert(irq_disable_count == 1 && irq_enable_count == 1);
		break;
	case 48:
		hibernation_image_restored = true;
		rom_stage = 2;
		rom_rti = 2;
		flr_error = -EIO;
		assert(!bcm4377_suspend(&dev));
		assert(bcm4377_restore(&dev) == -EIO);
		assert(b.needs_reset && !b.rom_ready && b.irq_blocked && !b.own_reset);
		assert(!b.power_lost_work.queued && !hci_resumes && flr_count == 1);
		assert(rom_reads == 2 && irq_disable_count == 1 && irq_enable_count == 1);
		break;
	case 49:
		hibernation_image_restored = true;
		pci_command = 0;
		assert(!bcm4377_suspend(&dev));
		assert(bcm4377_restore(&dev) == -EIO);
		assert(b.irq_blocked && !b.rom_ready && !b.power_lost_work.queued);
		assert(!hci_resumes && !flr_count && !rom_cfg_calls && !rom_reads);
		assert(irq_disable_count == 1 && irq_enable_count == 1);
		break;
	case 50:
		hw = bcm4377_hw_variants[BCM4377];
		h.reset = bcm4377_hci_reset;
		firmware_resume = true;
		timeout_during_resume = true;
		late_thaw_timeout = true;
		assert(!bcm4377_suspend(&dev));
		assert(!bcm4377_thaw(&dev));
		assert(hci_resumes == 1 && !b.quiesced && !late_thaw_timeout);
		assert(!b.needs_reset && !b.irq_blocked && !b.power_lost_work.queued);
		assert(!rom_cfg_calls && !rebind_count);
		assert(!bcm4377_timeout_blocked(&b));
		recover(&b);
		break;
	case 51:
		firmware_resume = true;
		timeout_during_resume = true;
		late_thaw_timeout = true;
		assert(!bcm4377_suspend(&dev));
		assert(!bcm4377_thaw(&dev));
		assert(hci_resumes == 1 && !b.resume_blocked && !late_thaw_timeout);
		assert(!b.resume_work.queued && !b.power_lost_work.queued);
		assert(!rom_cfg_calls && !rebind_count);
		h.flags = HCI_SETUP | HCI_AUTO_OFF;
		b.setup_retry_pending = true;
		assert(!b.setup_retry_work.work.queued && b.setup_retry_after_thaw);
		bcm4377_complete(&dev);
		assert(b.setup_retry_work.work.queued && !b.setup_retry_after_thaw);
		assert(!bcm4377_suspend(&dev));
		assert(!b.setup_retry_work.work.queued && b.setup_retry_blocked);
		break;
	case 52:
	case 53:
	case 57:
		if (control != 53) {
			hw = bcm4377_hw_variants[BCM4377];
			h.reset = bcm4377_hci_reset;
		} else {
			snapshot_prepare_seen = true;
		}
		/* For case 57, snapshot open happened before the module loaded. */
		requeue_during_thaw = true;
		assert(!bcm4377_timeout_blocked(&b));
		assert(!bcm4377_suspend(&dev));
		hibernation_image_pending = true;
		assert(!bcm4377_thaw(&dev));
		bcm4377_complete(&dev);
		assert(h.cmd_work.queued && !h.cmd_timer.work.queued);

		/* The command worker runs after .complete, during the image write. */
		h.cmd_work.queued = 0;
		hci_cmd_work(&h.cmd_work);
		assert(!h.cmd_q && h.cmd_timer.work.queued);
		h.cmd_timer.work.queued = 0;
		hci_cmd_timeout(&h.cmd_timer.work);
		assert(!rebind_count && !b.resume_work.queued);
		assert(bcm4377_timeout_blocked(&b));

		if (control != 53) {
			old_timeout_at_fence = true;
			assert(!bcm4377_ops.poweroff(&dev));
			assert(bcm4377_timeout_blocked(&b) && b.quiesced);
			assert(!old_timeout_at_fence && !rebind_count);
			hibernation_clear_image_pending();
			assert(!bcm4377_timeout_blocked(&b));
		} else {
			/* If writing fails, ending the attempt reopens recovery. */
			hibernation_clear_image_pending();
			recover(&b);
			assert(!bcm4377_timeout_blocked(&b) && reset_count == 1);
		}
		break;
	case 54:
	case 55:
	case 58:
		hw = bcm4377_hw_variants[BCM4377];
		h.reset = bcm4377_hci_reset;
		if (control != 55) {
			/* Case 58 opens /dev/snapshot before the Xen cancellation. */
			snapshot_prepare_seen = control == 58;
			assert(!bcm4377_suspend(&dev));
			assert(!bcm4377_thaw(&dev));
			bcm4377_complete(&dev);
		}
		recover(&b);
		assert(!bcm4377_timeout_blocked(&b));
		break;
	case 56:
		hw = bcm4377_hw_variants[BCM4377];
		h.reset = bcm4377_hci_reset;
		fixture_wakeup = true;
		wake_error = -EINVAL;
		timeout_during_resume = true;
		late_thaw_timeout = true;
		assert(bcm4377_suspend(&dev) == -EINVAL);
		assert(hci_resumes == 1 && !late_thaw_timeout && !rebind_count);
		assert(!bcm4377_timeout_blocked(&b) && !b.wake_armed);

		fixture_wakeup = false;
		endpoint_suspend_error = -EIO;
		late_thaw_timeout = true;
		assert(bcm4377_suspend(&dev) == -EIO);
		assert(hci_resumes == 2 && !late_thaw_timeout && !rebind_count);
		assert(!bcm4377_timeout_blocked(&b) && !b.quiesced);
		break;
	case 59:
		create_snapshot(&dev);
		rom_stage = 2;
		rom_rti = 2;
		ring_open_failures = 1;
		/* A failed ring open retries FLR with the PM device lock held. */
		abort_poweroff(&dev, false);
		/* Retry SNAPSHOT_POWER_OFF without SNAPSHOT_FREE or a thaw. */
		abort_poweroff(&dev, true);
		assert(workqueues_frozen && pm_hibernation_image_pending());
		assert(!b.power_lost_work.queued && !b.powering_off && !b.reset_with_pci_lock);
		assert(reset_count == 3 && open_count == 3 && hci_resumes == 3);
		assert(!h.suspended && (h.flags & HCI_UP));
		break;
	case 60:
	case 62:
		if (control == 60) {
			hw = bcm4377_hw_variants[BCM4377];
			h.reset = bcm4377_hci_reset;
		}
		create_snapshot(&dev);
		timeout_during_resume = true;
		late_thaw_timeout = true;
		abort_poweroff(&dev, true);
		assert(!b.power_lost_work.queued && !b.needs_reset && !late_thaw_timeout);
		assert(reset_count == 1 && open_count == 1 && hci_resumes == 2);
		assert(!h.suspended && (h.flags & HCI_UP));
		assert(bcm4377_timeout_blocked(&b) && !rebind_count);
		recover(&b);
		assert(reset_count == 1 && !rebind_count);

		/* snapshot_release clears the image state and thaws workqueues. */
		hibernation_clear_image_pending();
		workqueues_frozen = false;
		assert(!bcm4377_timeout_blocked(&b));
		recover(&b);
		break;
	case 61:
	case 64:
	case 65:
	case 66:
	case 69:
		if (control == 64) {
			h.flags = 0;
		} else {
			rom_stage = 2;
			rom_rti = 2;
		}
		/* The loaded image contains the state at .freeze with no .poweroff. */
		workqueues_frozen = true;
		assert(!bcm4377_ops.freeze(&dev));
		assert(!b.powering_off && !pm_hibernation_image_pending());
		hibernation_image_restored = true;
		pci_device_locked = true;
		assert(!bcm4377_ops.restore_noirq(&dev));
		assert(b.irq_blocked && !rom_reads);
		assert(!bcm4377_ops.restore(&dev));
		pci_device_locked = false;
		bcm4377_ops.complete(&dev);
		hibernation_image_restored = false;
		assert(!firmware_resume && !b.irq_blocked && b.rom_ready);
		assert(rom_reads == (control == 64 ? 2 : 4) && flr_count == (control != 64));
		assert(!reset_count && !hci_resumes);
		assert(b.power_lost_work.queued && h.suspended == (control != 64));
		recover(&b);
		assert(!reset_count && !rebind_count);

		if (control == 65)
			reset_error = -EIO;
		if (control == 66)
			resume_error = -EIO;
		if (control == 69)
			powered_update_error = -EIO;
		timeout_during_resume = true;
		late_thaw_timeout = true;
		workqueues_frozen = false;
		b.power_lost_work.queued = 0;
		bcm4377_power_lost_work(&b.power_lost_work);
		assert(!late_thaw_timeout && !rebind_count);
		if (control == 64 || control == 65) {
			assert(!hdev_is_powered(&h) && b.needs_reset && !open_count);
			assert(reset_count == (control == 65) && !hci_resumes);
			reset_error = 0;
			hci_req_sync_lock(&h);
			assert(!hci_dev_open_sync(&h));
			hci_req_sync_unlock(&h);
		} else {
			assert(hci_resumes == 1);
		}
		assert(hdev_is_powered(&h) && !b.needs_reset && !b.rom_ready);
		assert(!h.suspended && !h.scanning_paused && !h.advertising_paused);
		assert(!h.advertising_old_state && !h.discovery_paused);
		if (control == 65)
			assert(h.suspend_state == BT_RUNNING);
		assert(reset_count == 1 + (control == 65) && open_count == 1);

		/* The first runtime timeout must recover on the restored binding. */
		recover(&b);
		assert(reset_count == 1 + (control == 65) && rebind_count == 1);
		break;
	case 63:
		h.flags |= HCI_AUTO_OFF;
		h.power_off.work.queued = 1;
		create_snapshot(&dev);
		abort_poweroff(&dev, true);
		assert(workqueues_frozen && pm_hibernation_image_pending());
		assert(!hdev_is_powered(&h) && !(h.flags & (HCI_UP | HCI_RUNNING | HCI_AUTO_OFF)));
		assert(!h.power_off.work.queued && !b.power_lost_work.queued);
		assert(!reset_count && !open_count && !hci_resumes && b.needs_reset);
		break;
	case 67:
	case 68:
		/* pm_test=devices skips noirq. A later pre-image abort reaches it. */
		workqueues_frozen = true;
		rom_stage = 2;
		rom_rti = 2;
		assert(!bcm4377_ops.freeze(&dev));
		assert(b.quiesced && h.suspended);
		pci_device_locked = true;
		if (control == 68) {
			assert(!bcm4377_ops.restore_noirq(&dev));
			assert(!b.irq_blocked);
		}
		assert(!bcm4377_ops.restore(&dev));
		pci_device_locked = false;
		bcm4377_ops.complete(&dev);
		assert(!b.quiesced && !b.irq_blocked && !b.needs_reset);
		assert(!b.power_lost_work.queued && !bcm4377_timeout_blocked(&b));
		assert(!flr_count && !reset_count && !rom_reads && !rom_cfg_calls);
		assert(rom_stage == 2 && rom_rti == 2);
		assert(hci_resumes == 1 && hdev_is_powered(&h) && !h.suspended);
		break;
	case 70:
		/* Dark wake starts another device suspend without thawing workqueues. */
		workqueues_frozen = true;
		pci_device_locked = true;
		firmware_resume = true;
		resume_cycle(&dev);
		assert(b.power_lost_work.queued && h.suspended && !hci_resumes);
		ring_open_failures = 1;
		late_thaw_timeout = true;
		assert(!bcm4377_ops.suspend(&dev));
		assert(!b.power_lost_work.queued && !b.reset_with_pci_lock);
		assert(!late_thaw_timeout && !b.thawing && !b.needs_reset);
		assert(reset_count == 2 && open_count == 2 && hci_resumes == 1);
		assert(h.suspended && b.quiesced && quiesces == 2);
		assert(!bcm4377_ops.resume(&dev));
		pci_device_locked = false;
		run_firmware_worker(&b);
		assert(reset_count == 3 && open_count == 3 && hci_resumes == 2);
		assert_hci_running_state(&h);
		break;
	case 71:
		/* SNAPSHOT_POWER_OFF can follow image restore before SNAPSHOT_FREE. */
		restore_image(&dev);
		assert(b.power_lost_work.queued && h.suspended && !hci_resumes);
		abort_poweroff(&dev, true);
		assert(workqueues_frozen && !b.power_lost_work.queued);
		assert(!b.powering_off && !b.needs_reset && !b.quiesced);
		assert(reset_count == 2 && open_count == 2 && hci_resumes == 2);
		assert_hci_running_state(&h);
		break;
	case 72:
	case 73:
		restore_image(&dev);
		assert(h.suspended);
		hci_req_sync_lock(&h);
		assert(!hci_dev_close_sync(&h));
		assert_hci_running_state(&h);
		if (control == 73)
			assert(!hci_dev_open_sync(&h));
		hci_req_sync_unlock(&h);
		run_firmware_worker(&b);
		assert(!hci_resumes && !b.resume_blocked);
		if (control == 72) {
			assert(!hdev_is_powered(&h) && !reset_count && !open_count);
			hci_req_sync_lock(&h);
			assert(!hci_dev_open_sync(&h));
			hci_req_sync_unlock(&h);
		}
		assert(hdev_is_powered(&h) && reset_count == 1 && open_count == 1);
		assert(!b.tx_blocked);
		assert_hci_running_state(&h);
		break;
	case 74:
		close_before_req_lock = true;
		assert(!bcm4377_ops.suspend(&dev));
		assert(!close_before_req_lock && !hdev_is_powered(&h));
		assert(!bcm4377_ops.thaw(&dev));
		hci_req_sync_lock(&h);
		assert(!hci_dev_open_sync(&h));
		hci_req_sync_unlock(&h);
		assert_hci_running_state(&h);
		break;
	case 75:
		/* A recovering HCI request cannot wait for PM or unbind. */
		pci_device_locked = true;
		hci_req_sync_lock(&h);
		assert(bcm4377_reset_function(&b, false) == -EAGAIN);
		hci_req_sync_unlock(&h);
		assert(pci_device_locked && !b.own_reset && !flr_count);
		break;
	case 76:
		restore_image(&dev);
		reset_error = -EIO;
		pci_device_locked = true;
		assert(bcm4377_ops.poweroff(&dev) == -EIO);
		pci_device_locked = false;
		assert(!b.power_lost_work.queued && !b.powering_off && !b.thawing);
		assert(!b.resume_blocked && b.needs_reset && !hdev_is_powered(&h));
		assert(b.tx_blocked);
		assert_hci_running_state(&h);
		break;
	case 77:
	case 78:
		h.flags |= HCI_MGMT;
		restore_image(&dev);
		request_power_off(&h);
		assert(request.fn && pending && !mgmt_client.replies);
		if (control == 78)
			assert(!run_request(&h));
		run_firmware_worker(&b);
		assert(!pending && mgmt_client.replies == 1);
		assert(!mgmt_client.status && !mgmt_client.powered);
		if (control == 77)
			assert(run_request(&h) == -ECANCELED);
		assert(mgmt_client.replies == 1 && !hdev_is_powered(&h));
		assert(!open_count && !hci_resumes);
		assert_hci_running_state(&h);
		break;
	case 79:
	case 80:
	case 81:
		assert(!register_controller(&b));
		h.reset = bcm4377_hci_reset;
		if (control == 80) {
			restore_image(&dev);
		} else {
			firmware_resume = true;
			resume_cycle(&dev);
		}
		assert(h.discovery_paused && b.rom_ready);
		workqueues_frozen = false;
		if (control == 81)
			run_firmware_worker(&b);
		post_sleep(control == 80 ? PM_POST_HIBERNATION : PM_POST_SUSPEND);
		if (control != 81)
			run_firmware_worker(&b);
		assert(!rom_commands && inquiry_commands == 1);
		assert(hci_resumes == 1 && h.discovery.state == DISCOVERY_FINDING);
		break;
	case 82:
		h.flags |= HCI_MGMT;
		restore_image(&dev);
		request_during_close = true;
		run_firmware_worker(&b);
		assert(mgmt_client.replies == 1 && mgmt_client.status == MGMT_STATUS_BUSY);
		assert(!pending && !request.fn && open_count == 1);
		request_power_off(&h);
		run_request(&h);
		assert(mgmt_client.replies == 2 && !mgmt_client.status);
		assert(!mgmt_client.powered && !hdev_is_powered(&h));
		break;
	case 83:
		/* A request accepted before retained resume may still fail. */
		h.flags |= HCI_MGMT;
		assert(!bcm4377_ops.suspend(&dev));
		request_power_off(&h);
		power_off_error = -EIO;
		assert(!bcm4377_ops.resume(&dev));
		assert(run_request(&h) == -EIO);
		assert(mgmt_client.replies == 1 && mgmt_client.status == MGMT_STATUS_FAILED);
		assert(hdev_is_powered(&h) && hci_resumes == 1);
		assert_hci_running_state(&h);
		break;
	case 84:
	case 85:
	case 86:
	case 87: {
		bool power_off = control >= 86;

		h.flags |= HCI_MGMT;
		h.reset = bcm4377_hci_reset;
		h.discovery.state = DISCOVERY_STOPPED;
		h.ext_adv = true;
		if (control == 85 || control == 87) {
			restore_image(&dev);
		} else {
			firmware_resume = true;
			resume_cycle(&dev);
		}

		assert(!h.discovery_paused && b.rom_ready && b.power_lost_work.queued);
		workqueues_frozen = false;
		request_controller_command(&h, power_off);
		assert(run_request(&h) == -EBUSY);
		assert(mgmt_client.status == MGMT_STATUS_BUSY && mgmt_client.replies == 1);
		assert(!pending && !rom_commands && !rebind_count && hdev_is_powered(&h));
		assert(h.discovery.state == DISCOVERY_STOPPED);

		/* Even a direct Inquiry must be fenced at the transport. */
		if (!power_off) {
			hci_req_sync_lock(&h);
			assert(hci_inquiry_sync(&h, DISCOV_BREDR_INQUIRY_LEN, 0) == -EBUSY);
			hci_req_sync_unlock(&h);
		}

		run_firmware_worker(&b);
		request_controller_command(&h, power_off);
		assert(!run_request(&h));
		assert(!pending && !mgmt_client.status && mgmt_client.replies == 2);
		assert(!rom_commands && reset_count == 1 && open_count == 1);
		if (power_off) {
			assert(disable_commands == 1 && clear_commands == 1);
			assert(!mgmt_client.powered && !hdev_is_powered(&h));
		} else {
			assert(inquiry_commands == 1 && h.discovery.state == DISCOVERY_FINDING);
		}
		break;
	}
	case 88:
	case 89:
	case 90:
	case 91:
		discovery_type = control < 90 ? DISCOV_TYPE_LE : DISCOV_TYPE_INTERLEAVED;
		h.flags |= HCI_MGMT;
		h.discovery.state = DISCOVERY_STOPPED;
		h.discov_interleaved_timeout = 5120;
		if (control % 2) {
			restore_image(&dev);
		} else {
			firmware_resume = true;
			resume_cycle(&dev);
		}
		workqueues_frozen = false;
		assert(b.tx_blocked && h.suspended && !h.discovery_paused);
		try_discovery(&h);
		after_req_unlock = try_discovery_after_reopen;
		run_firmware_worker(&b);
		assert(!h.suspended && mgmt_client.replies == 2);
		try_discovery(&h);
		assert(!rom_commands);
		break;
	case 92:
	case 93:
		h.flags = HCI_SETUP | HCI_AUTO_OFF;
		cal_failures = 1;
		assert(bcm4377_hci_setup(&h) == -ETIMEDOUT);
		assert(!bcm4377_hci_close(&h) && b.setup_retry_work.work.queued);
		if (control == 92) {
			restore_image(&dev);
		} else {
			firmware_resume = true;
			resume_cycle(&dev);
			bcm4377_ops.complete(&dev);
		}
		assert(b.setup_retry_pending && !b.setup_retry_work.work.queued);
		run_firmware_worker(&b);
		assert(b.setup_retry_work.work.queued && !h.power_on.queued);
		b.setup_retry_work.work.queued = 0;
		bcm4377_setup_retry_work(&b.setup_retry_work.work);
		assert(!b.setup_retry_pending && h.power_on.queued);
		break;
	case 94: /* Start queued before suspend, rejected before thaw. */
	case 95: /* Cold resume. */
	case 96: /* Image restore. */
	case 97: /* Acknowledged before suspend, restarted at thaw. */
	case 98: /* Cold resume. */
	case 99: { /* Image restore. */
		struct mgmt_cp_start_discovery cp = { .type = DISCOV_TYPE_LE };
		bool established = control >= 97;

		board_j493 = false;
		h.reset = bcm4377_hci_reset;
		h.flags |= HCI_MGMT;
		h.discovery.state = DISCOVERY_STOPPED;
		assert(!start_discovery(&mgmt_client, &h, &cp, sizeof(cp)));
		assert(!mgmt_client.replies && h.discovery.state == DISCOVERY_STARTING);
		if (established)
			assert(!run_request(&h));
		else
			after_req_unlock = reject_queued_start;

		switch ((control - 94) % 3) {
		case 0:
			assert(!bcm4377_ops.freeze(&dev));
			assert(!bcm4377_ops.thaw(&dev));
			break;
		case 1:
			firmware_resume = true;
			resume_cycle(&dev);
			run_firmware_worker(&b);
			break;
		case 2:
			restore_image(&dev);
			run_firmware_worker(&b);
			break;
		}

		assert(!h.discovery_paused && mgmt_client.replies == 1);
		if (established) {
			assert(!mgmt_client.status && scan_enables == 2);
			assert(h.discovery.state == DISCOVERY_FINDING);
			assert(h.le_scan_disable.work.queued);
			assert(!start_discovery(&mgmt_client, &h, &cp, sizeof(cp)));
			assert(mgmt_client.status == MGMT_STATUS_BUSY && mgmt_client.replies == 2);
		} else {
			assert(!scan_enables && !h.le_scan_disable.work.queued);
			assert(h.discovery.state == DISCOVERY_STOPPED);
			discovery_type = DISCOV_TYPE_LE;
			try_discovery(&h);
		}
		break;
	}
	case 100: /* Freeze drains a queued retry under the PCI lock. */
	case 101: /* Retained thaw after the same contention. */
	case 102: /* Power-on wins the lock before freeze. */
	case 103: /* Retry is still on the freezable queue. */
	case 104: /* Power-on sees the PCI lock before freeze blocks retries. */
	case 105: /* A hardware error consumes the one setup retry. */
		board_j493 = false;
		h.flags = HCI_SETUP | HCI_AUTO_OFF;
		cal_failures = 1;
		assert(bcm4377_hci_setup(&h) == -ETIMEDOUT);
		assert(!bcm4377_hci_close(&h));
		if (control != 103)
			hand_off_setup_retry(&b);
		if (control == 104)
			pci_device_locked = true;
		if (control == 105)
			reset_error = -EIO;
		if (control == 102 || control >= 104)
			flush_work(&h.power_on);

		if (control == 101) {
			pci_device_locked = true;
			assert(!bcm4377_ops.freeze(&dev));
			assert(!bcm4377_ops.thaw(&dev));
			pci_device_locked = false;
			bcm4377_ops.complete(&dev);
		} else {
			restore_image(&dev);
			run_firmware_worker(&b);
		}

		if (control == 105) {
			assert(power_on_error == -EIO && !index_events && (h.flags & HCI_SETUP));
			assert(!b.setup_retry_pending && !b.setup_retry_work.work.queued);
			assert(!h.power_on.queued);
			break;
		}
		assert(power_on_error == (control <= 101 || control == 104 ? -EIO : 0));
		if (control != 102) {
			assert(!index_events && (h.flags & HCI_SETUP));
			hand_off_setup_retry(&b);
			flush_work(&h.power_on);
		}
		assert(index_events == 1 && !(h.flags & HCI_SETUP));
		assert(!b.setup_retry_pending && !b.setup_retry_work.work.queued);
		assert(!h.power_on.queued);
		break;
	case 106: /* Dispatch a queued power-off between the two resume callbacks. */
	case 107: /* Image restore. */
		board_j493 = false;
		h.flags |= HCI_MGMT;
		h.reset = bcm4377_hci_reset;
		h.discovery.state = DISCOVERY_STOPPED;
		h.ext_adv = true;
		request_power_off(&h);
		workqueues_frozen = true;
		pci_device_locked = true;
		assert(!(control == 106 ? bcm4377_ops.suspend(&dev) : bcm4377_ops.freeze(&dev)));
		assert(request.fn && !h.suspended && b.quiesced);
		firmware_resume = control == 106;
		hibernation_image_restored = !firmware_resume;
		controller_in_rom = true;
		assert(!(firmware_resume ? bcm4377_ops.resume_noirq(&dev) :
					   bcm4377_ops.restore_noirq(&dev)));
		assert(run_request(&h) == -EBUSY);
		assert(!rom_commands && !h.cmd_timer.work.queued);
		assert(!pending && mgmt_client.replies == 1);
		assert(mgmt_client.status == MGMT_STATUS_BUSY);
		break;
	case 108 ... 119: {
		const u8 types[] = { DISCOV_TYPE_BREDR, DISCOV_TYPE_LE, DISCOV_TYPE_INTERLEAVED };

		board_j493 = false;
		h.flags |= HCI_MGMT;
		h.reset = bcm4377_hci_reset;
		discovery_type = types[(control - 108) % 3];
		service_discovery = control % 6 >= 3;
		h.discovery.state = DISCOVERY_STOPPED;
		h.discov_interleaved_timeout = 5120;
		if (control >= 114) {
			restore_image(&dev);
		} else {
			firmware_resume = true;
			resume_cycle(&dev);
		}
		after_req_unlock = start_before_hci_resume;
		run_firmware_worker(&b);
		assert(!h.suspended && !submit_discovery(&h));
		assert(request.fn && !run_request(&h));
		assert(mgmt_client.replies == 2 && !mgmt_client.status);
		assert(h.discovery.state == DISCOVERY_FINDING);
		break;
	}
	case 120: /* Preallocation failed before freeze. */
	case 121: /* The retry also collides with the PCI lock at complete. */
		board_j493 = false;
		h.flags = HCI_SETUP | HCI_AUTO_OFF;
		cal_failures = 1;
		assert(bcm4377_hci_setup(&h) == -ETIMEDOUT);
		assert(!bcm4377_hci_close(&h));
		hand_off_setup_retry(&b);
		pci_device_locked = true;
		flush_work(&h.power_on);
		assert(power_on_error == -EIO && !index_events && b.setup_retry_pending);
		bcm4377_ops.complete(&dev);
		if (control == 121) {
			hand_off_setup_retry(&b);
			flush_work(&h.power_on);
			assert(power_on_error == -EIO && !index_events && b.setup_retry_pending);
		}
		pci_device_locked = false;
		hand_off_setup_retry(&b);
		flush_work(&h.power_on);
		assert(index_events == 1 && !(h.flags & HCI_SETUP));
		assert(!b.setup_retry_pending && !b.setup_retry_work.work.queued);
		assert(!h.power_on.queued);
		break;
	case 122:
	case 123:
		test_transport_drain(&dev, &h, control == 123);
		break;
	case 124 ... 131:
		test_sleep_close(&dev, &h, control % 2, (control - 124) / 2);
		break;
	case 132 ... 147:
		test_command_sleep(&dev, &h, control % 2, (control - 132) % 4 >= 2,
				   (control - 132) / 4);
		break;
	case 148 ... 153:
		test_sleep_credits(&dev, &h, control);
		break;
	case 154:
		test_link_security_status(&h);
		break;
	case 155: /* Retained thaw. */
	case 156: /* Cold poweroff rollback. */
		h.discovery.state = DISCOVERY_STOPPED;
		workqueues_frozen = true;
		pci_device_locked = true;
		if (control == 155)
			assert(!bcm4377_ops.freeze(&dev));
		else
			assert(!bcm4377_ops.poweroff(&dev));
		after_req_unlock = submit_after_hci_resume;
		if (control == 155) {
			assert(!bcm4377_ops.thaw(&dev));
		} else {
			controller_in_rom = true;
			assert(!bcm4377_ops.restore_noirq(&dev));
			assert(!bcm4377_ops.restore(&dev));
		}
		assert(inquiry_commands == 1 && !rom_commands);
		assert(h.req_status == HCI_REQ_PEND && h.cmd_timer.work.queued && !h.cmd_cnt);
		handle_cmd_cnt_and_timer(&h, 1);
		hci_cmd_sync_complete(&h, 0, inquiry.opcode, NULL);
		assert(h.req_status == HCI_REQ_DONE && !h.cmd_timer.work.queued);
		assert(h.cmd_cnt == 1);
		break;
 default:abort();
 }
	if (control == 6 || control == 27 || control == 44 || control == 45 ||
	    (control >= 48 && control <= 50) || control == 54 || control == 55 ||
	    control == 58 || (control >= 60 && control <= 62) ||
	    (control >= 64 && control <= 66) || control == 69)
		assert(rebind_count == 1);
	else
		assert(!rebind_count);
 assert(!request.fn);printf("case %s passed\n",argv[1]);return 0;
}
