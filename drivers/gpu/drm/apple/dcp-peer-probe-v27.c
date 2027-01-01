// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/kstrtox.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_modes.h>

#include "afk.h"
#include "connector.h"
#include "dcp-fabric.h"
#include "dcp-internal.h"
#include "dcp.h"
#include "dptx-service.h"
#include "dptxep.h"
#include "iomfb_internal.h"
#include "plane.h"

#include "dcp-peer-video-probe-v27.inc"
#include "dcp-peer-runtime-v27.inc"
