// SPDX-License-Identifier: GPL-2.0-only
/*
 * Aurora EL2 monitor attestation v1 guest driver (/dev/aurora-attest).
 *
 * Implements the proposed Aurora monitor attestation v1 transport over
 * Arm SMCCC64 vendor hypervisor fast calls (owner 6, negotiated SMCCC 1.1
 * conduit: SMC #0 under FEAT_NV2 virtual-EL2 monitors such as TPM_GUEST, or
 * HVC #0 under EL1-only monitors) with an explicitly discovered, guest-owned
 * 16 KiB coherent bounce page ("AAT1").
 *
 * The driver never probes unrelated hypervisors: it binds only to an
 * explicit device-tree node ("aurora,monitor-attest-v1") naming the agreed
 * 16 KiB reserved bounce region and verifies an active SMCCC 1.1 conduit
 * plus INFO negotiation before exposing /dev/aurora-attest.
 *
 * Every byte returned by the monitor is treated as untrusted and validated
 * against the AAT1 header, transaction ID, echoed 32-byte server challenge,
 * monotonic chunk offset, immutable total length, zero trailing padding, and
 * exact three-part bundle framing before reaching userspace.
 *
 * When the device tree carries the "aurora,gl2-ftpm-v2" node (and no SMCCC64
 * monitor node registered first), the driver exposes the resident GL2+SPRR
 * fTPM + Apple SEP DAK backend instead, and direct userspace access to the
 * committed SEP device attestation key on /dev/sep-key (oska(9,2) and
 * oskc2(9,2)) is latched closed for the life of that boot. On a boot whose
 * device tree omits "aurora,gl2-ftpm-v2", the enclave key remains reachable
 * from userspace as before, so an attestation only means something to a
 * verifier that also checks measured boot.
 */

#include <linux/apple_gl2_ftpm.h>
#include <linux/arm-smccc.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kconfig.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/aurora_attest.h>

#define AURORA_ATTEST_SMC_INFO		0xc600a710UL
#define AURORA_ATTEST_SMC_BEGIN		0xc600a711UL
#define AURORA_ATTEST_SMC_READ		0xc600a712UL
#define AURORA_ATTEST_SMC_CLOSE		0xc600a713UL

#define AURORA_ATTEST_PAGE_SIZE		16384U
#define AURORA_ATTEST_HDR_LEN		64U
#define AURORA_ATTEST_CHUNK_MAX		(AURORA_ATTEST_PAGE_SIZE - AURORA_ATTEST_HDR_LEN)
#define AURORA_ATTEST_MAGIC		0x31544141U /* ASCII "AAT1" LE */
#define AURORA_ATTEST_BUNDLE_HDR_LEN	12U
#define AURORA_ATTEST_BUNDLE_MIN	(AURORA_ATTEST_BUNDLE_HDR_LEN + 3U)
#define AURORA_ATTEST_BUNDLE_MAX	(AURORA_ATTEST_BUNDLE_HDR_LEN + \
					 AURORA_ATTEST_TPMS_MAX + \
					 AURORA_ATTEST_SIG_MAX + \
					 AURORA_ATTEST_DEVICE_MAX)

#define AURORA_ATTEST_TIMEOUT_MS	30000U

/* Signed 64-bit monitor status codes. */
#define AURORA_ATTEST_ST_OK		0LL
#define AURORA_ATTEST_ST_UNKNOWN_CALL	(-1LL)
#define AURORA_ATTEST_ST_BAD_ARGS	(-2LL)
#define AURORA_ATTEST_ST_PREREQ		(-3LL)
#define AURORA_ATTEST_ST_BUSY		(-4LL)
#define AURORA_ATTEST_ST_PENDING	(-5LL)
#define AURORA_ATTEST_ST_UNKNOWN_TX	(-6LL)
#define AURORA_ATTEST_ST_STATE_CHANGED	(-7LL)
#define AURORA_ATTEST_ST_TOO_LARGE	(-8LL)
#define AURORA_ATTEST_ST_INTERNAL	(-9LL)

struct aurora_attest_page_hdr {
	__le32 magic;
	__le16 version;
	__le16 hdr_len;
	__le64 tx_id;
	__le32 bundle_len;
	__le32 chunk_off;
	__le32 chunk_len;
	__le32 reserved;
	u8 nonce[AURORA_ATTEST_NONCE_LEN];
} __packed;

static_assert(sizeof(struct aurora_attest_page_hdr) == AURORA_ATTEST_HDR_LEN);
static_assert(sizeof(struct aurora_attest_info) == 16);
static_assert(sizeof(struct aurora_attest_req) == 104);
static_assert(offsetof(struct aurora_attest_req, ak_spki_len) == 100);

struct aurora_attest_bundle {
	const u8 *tpms;
	u32 tpms_len;
	const u8 *sig;
	u32 sig_len;
	const u8 *device;
	u32 device_len;
};

struct aurora_attest_dev {
	struct device *dev;
	struct miscdevice misc;
	struct mutex lock; /* serializes one in-flight transaction per guest */
	void *bounce;
	phys_addr_t bounce_ipa;
	u32 version;
	u32 page_size;
	u32 max_bundle;
	unsigned int poll_delay_us;
	unsigned int timeout_ms;
	bool use_gl2;
	void (*hvc_fn)(unsigned long a0, unsigned long a1,
		       unsigned long a2, unsigned long a3,
		       struct arm_smccc_res *res, void *ctx);
	void *hvc_ctx;
	int (*quote_fn)(const u8 nonce[32], struct gl2_ftpm_attest_reply *out);
	int (*sep_dak_fn)(const u8 digest[32], u8 *out_der, size_t cap,
			  size_t *out_len);
};

static bool aurora_attest_hv_registered;
static struct aurora_attest_dev *aurora_attest_gl2_dev;

static void aurora_attest_smccc_call(unsigned long a0, unsigned long a1,
				     unsigned long a2, unsigned long a3,
				     struct arm_smccc_res *res, void *ctx)
{
	arm_smccc_1_1_invoke(a0, a1, a2, a3, 0, 0, 0, 0, res);
}

static int aurora_attest_status_to_errno(s64 status)
{
	switch (status) {
	case AURORA_ATTEST_ST_OK:
		return 0;
	case AURORA_ATTEST_ST_UNKNOWN_CALL:
		return -EOPNOTSUPP;
	case AURORA_ATTEST_ST_BAD_ARGS:
		return -EINVAL;
	case AURORA_ATTEST_ST_PREREQ:
		return -EACCES;
	case AURORA_ATTEST_ST_BUSY:
		return -EBUSY;
	case AURORA_ATTEST_ST_PENDING:
		return -EAGAIN;
	case AURORA_ATTEST_ST_UNKNOWN_TX:
		return -ESTALE;
	case AURORA_ATTEST_ST_STATE_CHANGED:
		return -ERESTART;
	case AURORA_ATTEST_ST_TOO_LARGE:
		return -EMSGSIZE;
	case AURORA_ATTEST_ST_INTERNAL:
		return -EIO;
	default:
		/* Fail closed on any unrecognized monitor status. */
		return -EPROTO;
	}
}

static int aurora_attest_parse_bundle(const u8 *buf, u32 total_len,
				      struct aurora_attest_bundle *out)
{
	u32 tpms_len, sig_len, dev_len;
	u32 sum;

	if (total_len < AURORA_ATTEST_BUNDLE_MIN || total_len > AURORA_ATTEST_BUNDLE_MAX)
		return -EPROTO;

	tpms_len = get_unaligned_le32(buf + 0);
	sig_len = get_unaligned_le32(buf + 4);
	dev_len = get_unaligned_le32(buf + 8);

	if (tpms_len < 1 || tpms_len > AURORA_ATTEST_TPMS_MAX)
		return -EPROTO;
	if (sig_len < 1 || sig_len > AURORA_ATTEST_SIG_MAX)
		return -EPROTO;
	if (dev_len < 1 || dev_len > AURORA_ATTEST_DEVICE_MAX)
		return -EPROTO;

	if (check_add_overflow(AURORA_ATTEST_BUNDLE_HDR_LEN, tpms_len, &sum) ||
	    check_add_overflow(sum, sig_len, &sum) ||
	    check_add_overflow(sum, dev_len, &sum) ||
	    sum != total_len)
		return -EPROTO;

	out->tpms = buf + AURORA_ATTEST_BUNDLE_HDR_LEN;
	out->tpms_len = tpms_len;
	out->sig = out->tpms + tpms_len;
	out->sig_len = sig_len;
	out->device = out->sig + sig_len;
	out->device_len = dev_len;
	return 0;
}

static int aurora_attest_query_info(struct aurora_attest_dev *adev)
{
	struct arm_smccc_res res = {};
	s64 st;

	adev->hvc_fn(AURORA_ATTEST_SMC_INFO, 0, 0, 0, &res, adev->hvc_ctx);
	st = (s64)res.a0;
	if (st != AURORA_ATTEST_ST_OK)
		return aurora_attest_status_to_errno(st);

	if (res.a1 != AURORA_ATTEST_ABI_VERSION ||
	    res.a2 != AURORA_ATTEST_PAGE_SIZE ||
	    res.a3 < AURORA_ATTEST_BUNDLE_MIN ||
	    res.a3 > AURORA_ATTEST_BUNDLE_MAX)
		return -EPROTO;

	adev->version = (u32)res.a1;
	adev->page_size = (u32)res.a2;
	adev->max_bundle = (u32)res.a3;
	return 0;
}

static void aurora_attest_close_tx(struct aurora_attest_dev *adev, u64 tx_id)
{
	struct arm_smccc_res res = {};

	if (!tx_id)
		return;
	adev->hvc_fn(AURORA_ATTEST_SMC_CLOSE, tx_id, 0, 0, &res, adev->hvc_ctx);
}

static int aurora_attest_collect_raw(struct aurora_attest_dev *adev,
				     const u8 nonce[AURORA_ATTEST_NONCE_LEN],
				     u8 *bundle_buf, u32 *bundle_len_out)
{
	struct aurora_attest_page_hdr *hdr = adev->bounce;
	u8 *page_data = (u8 *)adev->bounce + AURORA_ATTEST_HDR_LEN;
	struct arm_smccc_res res;
	unsigned long deadline;
	u64 tx_id = 0;
	u32 expected_total = 0;
	u32 offset = 0;
	int ret;

	/* Reject an all-zero challenge N before trapping to EL2. */
	if (!memchr_inv(nonce, 0, AURORA_ATTEST_NONCE_LEN))
		return -EINVAL;

	/* Prepare clean BEGIN snapshot on the 16 KiB coherent bounce page. */
	memset(adev->bounce, 0, AURORA_ATTEST_PAGE_SIZE);
	hdr->magic = cpu_to_le32(AURORA_ATTEST_MAGIC);
	hdr->version = cpu_to_le16(AURORA_ATTEST_ABI_VERSION);
	hdr->hdr_len = cpu_to_le16(AURORA_ATTEST_HDR_LEN);
	memcpy(hdr->nonce, nonce, AURORA_ATTEST_NONCE_LEN);
	/* Order bounce-page BEGIN header writes before trapping to EL2. */
	dma_wmb();

	memset(&res, 0, sizeof(res));
	adev->hvc_fn(AURORA_ATTEST_SMC_BEGIN, (unsigned long)adev->bounce_ipa,
		     0, 0, &res, adev->hvc_ctx);
	if ((s64)res.a0 != AURORA_ATTEST_ST_OK) {
		ret = aurora_attest_status_to_errno((s64)res.a0);
		goto out_wipe;
	}
	tx_id = (u64)res.a1;
	if (!tx_id) {
		ret = -EPROTO;
		goto out_wipe;
	}

	deadline = jiffies + msecs_to_jiffies(adev->timeout_ms ?: AURORA_ATTEST_TIMEOUT_MS);

	for (;;) {
		u32 reg_total, reg_chunk, expected_chunk;
		struct aurora_attest_page_hdr snap;
		s64 st;

		memset(&res, 0, sizeof(res));
		adev->hvc_fn(AURORA_ATTEST_SMC_READ, (unsigned long)adev->bounce_ipa,
			     (unsigned long)tx_id, (unsigned long)offset,
			     &res, adev->hvc_ctx);
		st = (s64)res.a0;
		if (st == AURORA_ATTEST_ST_PENDING) {
			if (signal_pending(current)) {
				ret = -ERESTARTSYS;
				goto out_close;
			}
			if (time_after(jiffies, deadline)) {
				ret = -ETIMEDOUT;
				goto out_close;
			}
			if (adev->poll_delay_us)
				usleep_range(adev->poll_delay_us,
					     adev->poll_delay_us * 2);
			else
				cond_resched();
			continue;
		}
		if (st != AURORA_ATTEST_ST_OK) {
			ret = aurora_attest_status_to_errno(st);
			goto out_close;
		}

		/* Order bounce-page reads after EL2 READ completion. */
		dma_rmb();
		memcpy(&snap, hdr, sizeof(snap));

		if (le32_to_cpu(snap.magic) != AURORA_ATTEST_MAGIC ||
		    le16_to_cpu(snap.version) != AURORA_ATTEST_ABI_VERSION ||
		    le16_to_cpu(snap.hdr_len) != AURORA_ATTEST_HDR_LEN ||
		    le32_to_cpu(snap.reserved) != 0 ||
		    le64_to_cpu(snap.tx_id) != tx_id ||
		    memcmp(snap.nonce, nonce, AURORA_ATTEST_NONCE_LEN) != 0) {
			ret = -EPROTO;
			goto out_close;
		}

		if (res.a1 > adev->max_bundle || res.a2 > AURORA_ATTEST_CHUNK_MAX) {
			ret = -EPROTO;
			goto out_close;
		}
		reg_total = (u32)res.a1;
		reg_chunk = (u32)res.a2;

		if (le32_to_cpu(snap.bundle_len) != reg_total ||
		    le32_to_cpu(snap.chunk_off) != offset ||
		    le32_to_cpu(snap.chunk_len) != reg_chunk) {
			ret = -EPROTO;
			goto out_close;
		}

		if (offset == 0) {
			if (reg_total < AURORA_ATTEST_BUNDLE_MIN ||
			    reg_total > adev->max_bundle) {
				ret = -EPROTO;
				goto out_close;
			}
			expected_total = reg_total;
		} else if (reg_total != expected_total) {
			ret = -EPROTO;
			goto out_close;
		}

		expected_chunk = min_t(u32, AURORA_ATTEST_CHUNK_MAX,
				       expected_total - offset);
		if (reg_chunk == 0 || reg_chunk != expected_chunk) {
			ret = -EPROTO;
			goto out_close;
		}

		/* Trailing bytes beyond chunk_len on the bounce page must be zero. */
		if (reg_chunk < AURORA_ATTEST_CHUNK_MAX &&
		    memchr_inv(page_data + reg_chunk, 0,
			       AURORA_ATTEST_CHUNK_MAX - reg_chunk)) {
			ret = -EPROTO;
			goto out_close;
		}

		memcpy(bundle_buf + offset, page_data, reg_chunk);
		offset += reg_chunk;
		if (offset == expected_total)
			break;
	}

	*bundle_len_out = expected_total;
	ret = 0;

out_close:
	aurora_attest_close_tx(adev, tx_id);
out_wipe:
	memzero_explicit(adev->bounce, AURORA_ATTEST_PAGE_SIZE);
	return ret;
}

static int aurora_attest_collect_gl2(struct aurora_attest_dev *adev,
				     const u8 nonce[AURORA_ATTEST_NONCE_LEN],
				     u8 *bundle_out, u32 *bundle_len_out,
				     u8 *ak_spki_out, u32 *ak_spki_len_out)
{
	struct gl2_ftpm_attest_reply *qrep;
	int (*quote_fn)(const u8 nonce[32], struct gl2_ftpm_attest_reply *out);
	int (*sep_dak_fn)(const u8 digest[32], u8 *out_der, size_t cap,
			  size_t *out_len);
	u8 *dev_buf;
	size_t dev_len = 0;
	u32 total;
	int ret;

	if (!memchr_inv(nonce, 0, AURORA_ATTEST_NONCE_LEN))
		return -EINVAL;

	quote_fn = adev->quote_fn ?: apple_gl2_ftpm_attest_quote;
	sep_dak_fn = adev->sep_dak_fn ?: apple_gl2_ftpm_sep_attest_dak;

	qrep = kzalloc_obj(*qrep, GFP_KERNEL);
	if (!qrep)
		return -ENOMEM;

	dev_buf = kvzalloc(AURORA_ATTEST_DEVICE_MAX, GFP_KERNEL);
	if (!dev_buf) {
		kfree(qrep);
		return -ENOMEM;
	}

	ret = quote_fn(nonce, qrep);
	if (ret)
		goto out;

	ret = sep_dak_fn(qrep->binding_digest, dev_buf,
			 AURORA_ATTEST_DEVICE_MAX, &dev_len);
	if (ret)
		goto out;

	static_assert(sizeof(qrep->tpms) <= AURORA_ATTEST_TPMS_MAX);
	static_assert(sizeof(qrep->sig) <= AURORA_ATTEST_SIG_MAX);
	static_assert(sizeof(qrep->ak_spki) <= AURORA_ATTEST_AK_SPKI_MAX);

	if (dev_len == 0 || dev_len > AURORA_ATTEST_DEVICE_MAX) {
		ret = -EPROTO;
		goto out;
	}

	/*
	 * Bounded by AURORA_ATTEST_BUNDLE_MAX via the static_asserts and
	 * dev_len check above.
	 */
	total = AURORA_ATTEST_BUNDLE_HDR_LEN + sizeof(qrep->tpms) +
		sizeof(qrep->sig) + (u32)dev_len;

	put_unaligned_le32(sizeof(qrep->tpms), bundle_out + 0);
	put_unaligned_le32(sizeof(qrep->sig), bundle_out + 4);
	put_unaligned_le32((u32)dev_len, bundle_out + 8);
	memcpy(bundle_out + AURORA_ATTEST_BUNDLE_HDR_LEN,
	       qrep->tpms, sizeof(qrep->tpms));
	memcpy(bundle_out + AURORA_ATTEST_BUNDLE_HDR_LEN + sizeof(qrep->tpms),
	       qrep->sig, sizeof(qrep->sig));
	memcpy(bundle_out + AURORA_ATTEST_BUNDLE_HDR_LEN + sizeof(qrep->tpms) +
	       sizeof(qrep->sig), dev_buf, dev_len);
	memcpy(ak_spki_out, qrep->ak_spki, sizeof(qrep->ak_spki));
	*bundle_len_out = total;
	*ak_spki_len_out = sizeof(qrep->ak_spki);
	ret = 0;

out:
	kvfree_sensitive(dev_buf, AURORA_ATTEST_DEVICE_MAX);
	kfree_sensitive(qrep);
	return ret;
}

static long aurora_attest_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct aurora_attest_dev *adev = container_of(file->private_data,
						      struct aurora_attest_dev, misc);
	void __user *uarg = (void __user *)arg;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (adev->use_gl2 && !apple_gl2_ftpm_active())
		return -ENODEV;

	switch (cmd) {
	case AURORA_ATTEST_IOC_INFO: {
		struct aurora_attest_info info = {
			.version = adev->version,
			.page_size = adev->page_size,
			.max_bundle = adev->max_bundle,
			.flags = adev->use_gl2 ? AURORA_ATTEST_INFO_F_AK_SPKI : 0,
		};

		if (copy_to_user(uarg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case AURORA_ATTEST_IOC_COLLECT: {
		struct aurora_attest_req req;
		struct aurora_attest_bundle bundle;
		u8 ak_spki[AURORA_ATTEST_AK_SPKI_MAX];
		u32 ak_spki_len = 0;
		u8 *raw;
		u32 raw_len = 0;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		if (req.flags != 0 || req.reserved != 0)
			return -EINVAL;
		if (!req.tpms_ptr || !req.sig_ptr || !req.device_ptr)
			return -EINVAL;
		if (req.ak_spki_cap && !req.ak_spki_ptr)
			return -EINVAL;

		raw = kvzalloc(adev->max_bundle, GFP_KERNEL);
		if (!raw)
			return -ENOMEM;

		ret = mutex_lock_interruptible(&adev->lock);
		if (ret) {
			kvfree(raw);
			return ret;
		}
		ret = adev->use_gl2 ?
			aurora_attest_collect_gl2(adev, req.nonce, raw,
						  &raw_len, ak_spki,
						  &ak_spki_len) :
			aurora_attest_collect_raw(adev, req.nonce, raw, &raw_len);
		mutex_unlock(&adev->lock);
		if (ret) {
			memzero_explicit(ak_spki, sizeof(ak_spki));
			kvfree_sensitive(raw, adev->max_bundle);
			return ret;
		}

		ret = aurora_attest_parse_bundle(raw, raw_len, &bundle);
		if (ret) {
			memzero_explicit(ak_spki, sizeof(ak_spki));
			kvfree_sensitive(raw, adev->max_bundle);
			return ret;
		}

		req.tpms_len = bundle.tpms_len;
		req.sig_len = bundle.sig_len;
		req.device_len = bundle.device_len;
		req.ak_spki_len = ak_spki_len;

		if (req.tpms_cap < bundle.tpms_len ||
		    req.sig_cap < bundle.sig_len ||
		    req.device_cap < bundle.device_len ||
		    req.ak_spki_cap < ak_spki_len) {
			memzero_explicit(ak_spki, sizeof(ak_spki));
			kvfree_sensitive(raw, adev->max_bundle);
			if (copy_to_user(uarg, &req, sizeof(req)))
				return -EFAULT;
			return -EMSGSIZE;
		}

		if (copy_to_user(u64_to_user_ptr(req.tpms_ptr),
				 bundle.tpms, bundle.tpms_len) ||
		    copy_to_user(u64_to_user_ptr(req.sig_ptr),
				 bundle.sig, bundle.sig_len) ||
		    copy_to_user(u64_to_user_ptr(req.device_ptr),
				 bundle.device, bundle.device_len) ||
		    (ak_spki_len &&
		     copy_to_user(u64_to_user_ptr(req.ak_spki_ptr),
				  ak_spki, ak_spki_len)) ||
		    copy_to_user(uarg, &req, sizeof(req))) {
			memzero_explicit(ak_spki, sizeof(ak_spki));
			kvfree_sensitive(raw, adev->max_bundle);
			return -EFAULT;
		}

		memzero_explicit(ak_spki, sizeof(ak_spki));
		kvfree_sensitive(raw, adev->max_bundle);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations aurora_attest_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = aurora_attest_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int aurora_attest_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *mem_np;
	struct aurora_attest_dev *adev;
	struct resource res;
	int ret;

	if (arm_smccc_1_1_get_conduit() == SMCCC_CONDUIT_NONE) {
		dev_info(dev, "SMCCC 1.1 conduit unavailable; skipping monitor attestation\n");
		return -ENODEV;
	}

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem_np)
		return dev_err_probe(dev, -ENODEV, "missing bounce memory-region\n");

	ret = of_address_to_resource(mem_np, 0, &res);
	of_node_put(mem_np);
	if (ret)
		return dev_err_probe(dev, ret, "invalid bounce memory-region\n");

	if (!IS_ALIGNED(res.start, AURORA_ATTEST_PAGE_SIZE) ||
	    resource_size(&res) != AURORA_ATTEST_PAGE_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "bounce region must be 16 KiB aligned and 16 KiB in size\n");

	adev = devm_kzalloc(dev, sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->dev = dev;
	mutex_init(&adev->lock);
	adev->bounce_ipa = res.start;
	adev->poll_delay_us = 1000;
	adev->timeout_ms = AURORA_ATTEST_TIMEOUT_MS;
	adev->hvc_fn = aurora_attest_smccc_call;
	adev->bounce = devm_memremap(dev, res.start, AURORA_ATTEST_PAGE_SIZE,
				     MEMREMAP_WB);
	if (IS_ERR(adev->bounce))
		return PTR_ERR(adev->bounce);

	ret = aurora_attest_query_info(adev);
	if (ret)
		return dev_err_probe(dev, ret, "EL2 monitor INFO handshake failed\n");

	adev->misc.minor = MISC_DYNAMIC_MINOR;
	adev->misc.name = "aurora-attest";
	adev->misc.fops = &aurora_attest_fops;
	adev->misc.mode = 0600;
	adev->misc.parent = dev;

	ret = misc_register(&adev->misc);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, adev);
	aurora_attest_hv_registered = true;
	dev_info(dev, "EL2 monitor attestation v%u ready (page=%u, max_bundle=%u)\n",
		 adev->version, adev->page_size, adev->max_bundle);
	return 0;
}

static void aurora_attest_remove(struct platform_device *pdev)
{
	struct aurora_attest_dev *adev = platform_get_drvdata(pdev);

	aurora_attest_hv_registered = false;
	misc_deregister(&adev->misc);
	mutex_lock(&adev->lock);
	memzero_explicit(adev->bounce, AURORA_ATTEST_PAGE_SIZE);
	mutex_unlock(&adev->lock);
}

static const struct of_device_id aurora_attest_of_match[] = {
	{ .compatible = "aurora,monitor-attest-v1" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, aurora_attest_of_match);

static struct platform_driver aurora_attest_driver = {
	.probe = aurora_attest_probe,
	.remove = aurora_attest_remove,
	.driver = {
		.name = "aurora-attest",
		.of_match_table = aurora_attest_of_match,
		.suppress_bind_attrs = true,
	},
};

static int __init aurora_attest_init(void)
{
	int ret;

	ret = platform_driver_register(&aurora_attest_driver);
	if (ret)
		return ret;

	if (!aurora_attest_hv_registered && apple_gl2_ftpm_dt_present()) {
		struct aurora_attest_dev *adev;

		adev = kzalloc_obj(*adev, GFP_KERNEL);
		if (!adev) {
			platform_driver_unregister(&aurora_attest_driver);
			return -ENOMEM;
		}

		mutex_init(&adev->lock);
		adev->use_gl2 = true;
		adev->version = AURORA_ATTEST_ABI_VERSION;
		adev->page_size = AURORA_ATTEST_PAGE_SIZE;
		adev->max_bundle = AURORA_ATTEST_BUNDLE_MAX;
		adev->quote_fn = apple_gl2_ftpm_attest_quote;
		adev->sep_dak_fn = apple_gl2_ftpm_sep_attest_dak;
		adev->misc.minor = MISC_DYNAMIC_MINOR;
		adev->misc.name = "aurora-attest";
		adev->misc.fops = &aurora_attest_fops;
		adev->misc.mode = 0600;

		ret = misc_register(&adev->misc);
		if (ret) {
			kfree(adev);
			platform_driver_unregister(&aurora_attest_driver);
			return ret;
		}
		aurora_attest_gl2_dev = adev;
		pr_info("aurora-attest: GL2+SPRR fTPM + SEP DAK backend registered (v%u, max_bundle=%u)\n",
			adev->version, adev->max_bundle);
	}

	return 0;
}

static void __exit aurora_attest_exit(void)
{
	if (aurora_attest_gl2_dev) {
		misc_deregister(&aurora_attest_gl2_dev->misc);
		kfree(aurora_attest_gl2_dev);
		aurora_attest_gl2_dev = NULL;
	}
	platform_driver_unregister(&aurora_attest_driver);
}

late_initcall(aurora_attest_init);
module_exit(aurora_attest_exit);

#if IS_ENABLED(CONFIG_APPLE_AURORA_ATTEST_KUNIT_TEST)
#include "aurora-attest-test.c"
#endif

MODULE_DESCRIPTION("Aurora EL2 monitor attestation v1 guest transport");
MODULE_LICENSE("GPL");
