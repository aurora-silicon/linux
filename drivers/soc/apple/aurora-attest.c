// SPDX-License-Identifier: GPL-2.0-only
/*
 * Aurora attestation v1 driver (/dev/aurora-attest).
 *
 * When the device tree carries the "aurora,gl2-ftpm-v1" node, exposes a
 * root-only character device backed by the resident GL2+SPRR fTPM and the
 * Apple SEP device attestation key (DAK). Direct userspace access to the
 * committed SEP device attestation key on /dev/sep-key (oska(9,2) and
 * oskc2(9,2)) is latched closed for the life of that boot. On a boot whose
 * device tree omits "aurora,gl2-ftpm-v1", the enclave key remains reachable
 * from userspace as before, so an attestation only means something to a
 * verifier that also checks measured boot.
 */

#include <linux/apple_gl2_ftpm.h>
#include <linux/aurora_attest.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/kconfig.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#define AURORA_ATTEST_PAGE_SIZE		16384U
#define AURORA_ATTEST_BUNDLE_HDR_LEN	12U
#define AURORA_ATTEST_BUNDLE_MIN	(AURORA_ATTEST_BUNDLE_HDR_LEN + 3U)
#define AURORA_ATTEST_BUNDLE_MAX	(AURORA_ATTEST_BUNDLE_HDR_LEN + \
					 AURORA_ATTEST_TPMS_MAX + \
					 AURORA_ATTEST_SIG_MAX + \
					 AURORA_ATTEST_DEVICE_MAX)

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
	struct miscdevice misc;
	struct mutex lock; /* serializes one in-flight transaction */
	u32 version;
	u32 page_size;
	u32 max_bundle;
	int (*quote_fn)(const u8 nonce[32], struct gl2_ftpm_attest_reply *out);
	int (*sep_dak_fn)(const u8 digest[32], u8 *out_der, size_t cap,
			  size_t *out_len);
};

static struct aurora_attest_dev *aurora_attest_gl2_dev;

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

	if (!apple_gl2_ftpm_active())
		return -ENODEV;

	switch (cmd) {
	case AURORA_ATTEST_IOC_INFO: {
		struct aurora_attest_info info = {
			.version = adev->version,
			.page_size = adev->page_size,
			.max_bundle = adev->max_bundle,
			.flags = AURORA_ATTEST_INFO_F_AK_SPKI,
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
		ret = aurora_attest_collect_gl2(adev, req.nonce, raw,
						&raw_len, ak_spki,
						&ak_spki_len);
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

static int __init aurora_attest_init(void)
{
	struct aurora_attest_dev *adev;
	int ret;

	if (!apple_gl2_ftpm_dt_present())
		return 0;

	adev = kzalloc_obj(*adev, GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	mutex_init(&adev->lock);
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
		return ret;
	}
	aurora_attest_gl2_dev = adev;
	pr_info("aurora-attest: GL2+SPRR fTPM + SEP DAK backend registered (v%u, max_bundle=%u)\n",
		adev->version, adev->max_bundle);
	return 0;
}

static void __exit aurora_attest_exit(void)
{
	if (aurora_attest_gl2_dev) {
		misc_deregister(&aurora_attest_gl2_dev->misc);
		kfree(aurora_attest_gl2_dev);
		aurora_attest_gl2_dev = NULL;
	}
}

late_initcall(aurora_attest_init);
module_exit(aurora_attest_exit);

#if IS_ENABLED(CONFIG_APPLE_AURORA_ATTEST_KUNIT_TEST)
#include "aurora-attest-test.c"
#endif

MODULE_DESCRIPTION("Aurora attestation v1 transport");
MODULE_LICENSE("GPL");
