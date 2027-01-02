// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple SEP trusted-key shim: registration rules, option
 * rejection, concurrent drain of active callbacks across sep_tk_unregister(),
 * and lockdep-clean keyring round-trips. Included from trusted_shim.c.
 */

#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/key.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define TK_TEST_MAGIC 0x5a5a5a5aU

struct tk_test_ctx {
	u32 magic;
};

static struct {
	int init_ret;
	int init_calls;
	int seal_calls;
	int unseal_calls;
	int random_calls;
	int exit_calls;
	bool block_ops;
	bool magic_ok;
	struct tk_test_ctx *ctx;
	struct completion entered;
	struct completion release;
	struct completion unreg_finished;
} tk_fake;

static void tk_fake_reset(void)
{
	memset(&tk_fake, 0, sizeof(tk_fake));
	init_completion(&tk_fake.entered);
	init_completion(&tk_fake.release);
	init_completion(&tk_fake.unreg_finished);
}

static int tk_fake_init(void)
{
	tk_fake.init_calls++;
	return tk_fake.init_ret;
}

static void tk_fake_exit(void)
{
	tk_fake.exit_calls++;
}

static int tk_fake_init_key_type(void)
{
	tk_fake.init_calls++;
	return sep_tk_register_key_type();
}

static void tk_fake_exit_key_type(void)
{
	tk_fake.exit_calls++;
	sep_tk_unregister_key_type();
}

static void tk_fake_wait_and_check_ctx(void)
{
	struct tk_test_ctx *ctx;

	if (!tk_fake.block_ops)
		return;

	complete(&tk_fake.entered);
	wait_for_completion_timeout(&tk_fake.release, HZ * 5);
	ctx = READ_ONCE(tk_fake.ctx);
	if (ctx && READ_ONCE(ctx->magic) == TK_TEST_MAGIC)
		WRITE_ONCE(tk_fake.magic_ok, true);
}

static int tk_fake_seal(struct trusted_key_payload *p, char *datablob)
{
	unsigned int i;

	tk_fake.seal_calls++;
	tk_fake_wait_and_check_ctx();
	if (p) {
		for (i = 0; i < p->key_len && i < MAX_BLOB_SIZE; i++)
			p->blob[i] = p->key[i] ^ 0x5a;
		p->blob_len = p->key_len;
	}
	return 0;
}

static int tk_fake_unseal(struct trusted_key_payload *p, char *datablob)
{
	unsigned int i;

	tk_fake.unseal_calls++;
	tk_fake_wait_and_check_ctx();
	if (p) {
		for (i = 0; i < p->blob_len && i < MAX_KEY_SIZE; i++)
			p->key[i] = p->blob[i] ^ 0x5a;
		p->key_len = p->blob_len;
	}
	return 0;
}

static int tk_fake_random(unsigned char *key, size_t key_len)
{
	size_t i;

	tk_fake.random_calls++;
	tk_fake_wait_and_check_ctx();
	for (i = 0; i < key_len; i++)
		key[i] = (unsigned char)(i + 1);
	return (int)key_len;
}

static int trusted_shim_test_init(struct kunit *test)
{
	int ret;

	test->priv = NULL;
	tk_fake_reset();
	ret = sep_tk_register(tk_fake_init, tk_fake_seal, tk_fake_unseal,
			      tk_fake_random, tk_fake_exit);
	if (ret == -EBUSY || ret == -ENODEV)
		kunit_skip(test, "another trusted-key source holds the slot (%d)",
			   ret);
	KUNIT_ASSERT_EQ(test, ret, 0);
	test->priv = (void *)1UL;
	sep_tk_unregister();
	tk_fake_reset();
	return 0;
}

static void trusted_shim_test_exit(struct kunit *test)
{
	if (test->priv)
		sep_tk_unregister();
}

static void trusted_shim_registration_rules(struct kunit *test)
{
	u8 buf[16];

	KUNIT_EXPECT_EQ(test, sep_tk_register(NULL, tk_fake_seal,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), -EINVAL);
	KUNIT_EXPECT_EQ(test, sep_tk_register(tk_fake_init, NULL,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), -EINVAL);
	KUNIT_EXPECT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      NULL, tk_fake_random,
					      tk_fake_exit), -EINVAL);

	/* Failed init() must roll back stored callbacks so none leak. */
	tk_fake.init_ret = -EIO;
	KUNIT_EXPECT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), -EIO);
	KUNIT_EXPECT_EQ(test, tk_seal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_unseal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_get_random(buf, sizeof(buf)), -ENODEV);

	/* Normal registration, duplicate rejection, and idempotent unregister. */
	tk_fake.init_ret = 0;
	KUNIT_ASSERT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), 0);
	KUNIT_EXPECT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), -EBUSY);

	/* A skipped test that never acquired the slot must not tear it down. */
	{
		struct kunit skipped = { .priv = NULL };

		trusted_shim_test_exit(&skipped);
		KUNIT_EXPECT_EQ(test, tk_fake.exit_calls, 0);
	}

	sep_tk_unregister();
	KUNIT_EXPECT_EQ(test, tk_fake.exit_calls, 1);
	sep_tk_unregister();
	KUNIT_EXPECT_EQ(test, tk_fake.exit_calls, 1);
}

static void trusted_shim_options_and_unregistered(struct kunit *test)
{
	u8 buf[16];

	KUNIT_EXPECT_EQ(test, tk_seal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_unseal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_get_random(buf, sizeof(buf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_fake.seal_calls + tk_fake.unseal_calls +
			tk_fake.random_calls, 0);

	KUNIT_ASSERT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      tk_fake_unseal, NULL,
					      tk_fake_exit), 0);
	KUNIT_EXPECT_EQ(test, tk_seal(NULL, "keyhandle=0x1"), -EINVAL);
	KUNIT_EXPECT_EQ(test, tk_unseal(NULL, "  pcrinfo=1"), -EINVAL);
	KUNIT_EXPECT_EQ(test, tk_fake.seal_calls + tk_fake.unseal_calls, 0);

	KUNIT_EXPECT_EQ(test, tk_seal(NULL, " \t "), 0);
	KUNIT_EXPECT_EQ(test, tk_unseal(NULL, ""), 0);
	KUNIT_EXPECT_EQ(test, tk_get_random(buf, sizeof(buf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_fake.seal_calls, 1);
	KUNIT_EXPECT_EQ(test, tk_fake.unseal_calls, 1);
}

enum tk_test_op {
	TK_OP_SEAL,
	TK_OP_UNSEAL,
	TK_OP_RANDOM,
};

struct tk_caller_work {
	struct work_struct work;
	enum tk_test_op op;
	struct trusted_key_payload *payload;
	u8 rand_buf[32];
	int ret;
};

static void tk_caller_work_fn(struct work_struct *w)
{
	struct tk_caller_work *cw = container_of(w, struct tk_caller_work,
						 work);

	switch (cw->op) {
	case TK_OP_SEAL:
		cw->ret = tk_seal(cw->payload, NULL);
		break;
	case TK_OP_UNSEAL:
		cw->ret = tk_unseal(cw->payload, NULL);
		break;
	case TK_OP_RANDOM:
		cw->ret = tk_get_random(cw->rand_buf, sizeof(cw->rand_buf));
		break;
	}
}

static void tk_unreg_work_fn(struct work_struct *w)
{
	sep_tk_unregister();
	complete(&tk_fake.unreg_finished);
}

static void trusted_shim_check_drain_op(struct kunit *test, enum tk_test_op op)
{
	struct tk_caller_work cw;
	struct work_struct unreg_work;
	struct tk_test_ctx *ctx;
	struct trusted_key_payload *payload;
	bool entered_ok, blocked_while_inflight, unreg_ok;

	tk_fake_reset();
	tk_fake.block_ops = true;

	KUNIT_ASSERT_EQ(test, sep_tk_register(tk_fake_init, tk_fake_seal,
					      tk_fake_unseal, tk_fake_random,
					      tk_fake_exit), 0);

	payload = kzalloc_obj(*payload);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	payload->key_len = 32;
	payload->blob_len = 32;

	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		kfree(payload);
		KUNIT_ASSERT_NOT_NULL(test, ctx);
	}
	ctx->magic = TK_TEST_MAGIC;
	WRITE_ONCE(tk_fake.ctx, ctx);

	memset(&cw, 0, sizeof(cw));
	INIT_WORK_ONSTACK(&cw.work, tk_caller_work_fn);
	cw.op = op;
	cw.payload = payload;
	INIT_WORK_ONSTACK(&unreg_work, tk_unreg_work_fn);

	queue_work(system_unbound_wq, &cw.work);
	entered_ok = wait_for_completion_timeout(&tk_fake.entered, HZ * 5) != 0;

	queue_work(system_unbound_wq, &unreg_work);
	blocked_while_inflight =
		!wait_for_completion_timeout(&tk_fake.unreg_finished,
					     msecs_to_jiffies(40));

	complete(&tk_fake.release);
	unreg_ok = wait_for_completion_timeout(&tk_fake.unreg_finished,
					       HZ * 5) != 0;

	/*
	 * Free ctx immediately after sep_tk_unregister() returns, matching
	 * Rust's SepData Arc reclamation in trusted.rs::unregister().
	 */
	if (unreg_ok) {
		WRITE_ONCE(tk_fake.ctx, NULL);
		kfree(ctx);
		ctx = NULL;
	}

	flush_work(&cw.work);
	flush_work(&unreg_work);
	destroy_work_on_stack(&cw.work);
	destroy_work_on_stack(&unreg_work);
	kfree(ctx);
	kfree(payload);

	KUNIT_EXPECT_TRUE(test, entered_ok);
	KUNIT_EXPECT_TRUE(test, blocked_while_inflight);
	KUNIT_EXPECT_TRUE(test, unreg_ok);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(tk_fake.magic_ok));
	if (op == TK_OP_RANDOM)
		KUNIT_EXPECT_EQ(test, cw.ret, (int)sizeof(cw.rand_buf));
	else
		KUNIT_EXPECT_EQ(test, cw.ret, 0);

	/* Post-unregister dispatch must fail cleanly without hitting ctx. */
	KUNIT_EXPECT_EQ(test, tk_seal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_unseal(NULL, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, tk_get_random(cw.rand_buf, sizeof(cw.rand_buf)),
			-ENODEV);
}

static void trusted_shim_unregister_drains_inflight_ops(struct kunit *test)
{
	trusted_shim_check_drain_op(test, TK_OP_SEAL);
	trusted_shim_check_drain_op(test, TK_OP_UNSEAL);
	trusted_shim_check_drain_op(test, TK_OP_RANDOM);
}

static void trusted_shim_keyring_lockdep_roundtrip(struct kunit *test)
{
	static const char load_cmd[] =
		"load 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20";
	char load_bad_cmd[sizeof(load_cmd) + 16];
	struct key *ring;
	key_ref_t kref, load_ref, bad_ref;
	int ret;

	ret = sep_tk_register(tk_fake_init_key_type, tk_fake_seal,
			      tk_fake_unseal, tk_fake_random,
			      tk_fake_exit_key_type);
	if (ret == -EEXIST)
		kunit_skip(test, "key_type_trusted already registered");
	KUNIT_ASSERT_EQ(test, ret, 0);

	ring = keyring_alloc("sep_tk_kunit", GLOBAL_ROOT_UID, GLOBAL_ROOT_GID,
			     current_cred(), KEY_POS_ALL,
			     KEY_ALLOC_NOT_IN_QUOTA, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ring));

	kref = key_create_or_update(make_key_ref(ring, 1), "trusted",
				    "sep_tk_kunit_key", "new 32", 6,
				    KEY_POS_ALL, KEY_ALLOC_NOT_IN_QUOTA);
	KUNIT_EXPECT_FALSE(test, IS_ERR(kref));
	if (!IS_ERR(kref))
		key_ref_put(kref);

	KUNIT_EXPECT_EQ(test, tk_fake.random_calls, 1);
	KUNIT_EXPECT_EQ(test, tk_fake.seal_calls, 1);

	/* Trailing options after key length must be rejected with -EINVAL. */
	bad_ref = key_create_or_update(make_key_ref(ring, 1), "trusted",
				       "sep_tk_kunit_bad",
				       "new 32 keyhandle=0x1", 20,
				       KEY_POS_ALL, KEY_ALLOC_NOT_IN_QUOTA);
	KUNIT_EXPECT_TRUE(test, IS_ERR(bad_ref));
	if (IS_ERR(bad_ref))
		KUNIT_EXPECT_EQ(test, PTR_ERR(bad_ref), -EINVAL);
	else
		key_ref_put(bad_ref);
	KUNIT_EXPECT_EQ(test, tk_fake.seal_calls, 1);

	/* "load <hex>" exercises tk_unseal() under key_construction_mutex. */
	load_ref = key_create_or_update(make_key_ref(ring, 1), "trusted",
					"sep_tk_kunit_load", load_cmd,
					sizeof(load_cmd) - 1, KEY_POS_ALL,
					KEY_ALLOC_NOT_IN_QUOTA);
	KUNIT_EXPECT_FALSE(test, IS_ERR(load_ref));
	if (!IS_ERR(load_ref))
		key_ref_put(load_ref);
	KUNIT_EXPECT_EQ(test, tk_fake.unseal_calls, 1);

	/* Trailing options on "load" must also be rejected with -EINVAL. */
	ret = scnprintf(load_bad_cmd, sizeof(load_bad_cmd), "%s keyhandle=0x1",
			load_cmd);
	bad_ref = key_create_or_update(make_key_ref(ring, 1), "trusted",
				       "sep_tk_kunit_load_bad", load_bad_cmd,
				       ret, KEY_POS_ALL, KEY_ALLOC_NOT_IN_QUOTA);
	KUNIT_EXPECT_TRUE(test, IS_ERR(bad_ref));
	if (IS_ERR(bad_ref))
		KUNIT_EXPECT_EQ(test, PTR_ERR(bad_ref), -EINVAL);
	else
		key_ref_put(bad_ref);
	KUNIT_EXPECT_EQ(test, tk_fake.unseal_calls, 1);

	key_put(ring);
	sep_tk_unregister();
	KUNIT_EXPECT_EQ(test, tk_fake.exit_calls, 1);
}

/*
 * Invoked from trusted.rs KUnit to exercise the real Rust callbacks through
 * trusted_shim.c's indirect function pointers (and kCFI type checks under
 * CONFIG_CFI). Returns 0 when every callback dispatches cleanly or when
 * another trusted-key source already owns the slot.
 */
int sep_tk_kunit_exercise_callbacks(sep_tk_init_fn init,
				    sep_tk_init_fn noop_init,
				    sep_tk_seal_fn seal,
				    sep_tk_unseal_fn unseal,
				    sep_tk_random_fn random,
				    sep_tk_exit_fn noop_exit)
{
	u8 buf[16];
	int ret;

	/* Exercise real tk_init() via rs_init; with no SepData it returns -ENODEV. */
	ret = sep_tk_register(init, seal, unseal, random, noop_exit);
	if (ret == -EBUSY)
		return 0;
	if (ret != -ENODEV)
		return ret ? ret : -EIO;

	/* Register with no-op init/exit so seal, unseal, random and exit run. */
	ret = sep_tk_register(noop_init, seal, unseal, random, noop_exit);
	if (ret == -EBUSY || ret == -ENODEV)
		return 0;
	if (ret)
		return ret;

	ret = tk_seal(NULL, NULL);
	if (ret != -ENODEV)
		goto out_unreg;

	ret = tk_unseal(NULL, NULL);
	if (ret != -ENODEV)
		goto out_unreg;

	ret = tk_get_random(buf, sizeof(buf));
	if (ret != -ENODEV)
		goto out_unreg;

	sep_tk_unregister();
	return 0;

out_unreg:
	sep_tk_unregister();
	return ret ? ret : -EIO;
}

static struct kunit_case trusted_shim_test_cases[] = {
	KUNIT_CASE(trusted_shim_registration_rules),
	KUNIT_CASE(trusted_shim_options_and_unregistered),
	KUNIT_CASE(trusted_shim_unregister_drains_inflight_ops),
	KUNIT_CASE(trusted_shim_keyring_lockdep_roundtrip),
	{}
};

static struct kunit_suite trusted_shim_test_suite = {
	.name = "apple_sep_trusted_shim",
	.init = trusted_shim_test_init,
	.exit = trusted_shim_test_exit,
	.test_cases = trusted_shim_test_cases,
};

kunit_test_suite(trusted_shim_test_suite);
