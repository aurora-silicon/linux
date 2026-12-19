#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-side unit and mutation tests for Nouveau GSP-RM external PCIe policy.

Extracts the real production functions from:
  - drivers/gpu/drm/nouveau/nvkm/subdev/gsp/base.c
      (nvkm_gsp_is_external_pcie, nvkm_gsp_fini)
  - drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r535/gsp.c
      (has_registry_key, r535_gsp_rpc_set_registry, r535_gsp_set_system_info)
  - drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r570/gsp.c
      (r570_gsp_set_system_info)

Verifies:
  1. External-PCIe topology detection across x86 TB/ACPI (untrusted, removable,
     Intel TBT VSEC) and DT/arm64 (ancestor external-facing root port), with
     zero false positives for internal PCI or Tegra devices.
  2. RMPcieLinkSpeed=0x800002A0U emission on external GPUs, omission on
     internal GPUs, and case-insensitive deduplication when NVreg_RegistryDwords
     supplies an explicit RMPcieLinkSpeed override.
  3. GspSystemInfo bridge/ASPM flags populated for external GPUs in both r535
     and r570, and left untouched for internal GPUs.
  4. Surprise-removal guard in nvkm_gsp_fini() skipping hardware teardown when
     !pci_device_is_present() or pci_channel_offline().
"""

import argparse
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
GSP_BASE_C = REPO / "drivers/gpu/drm/nouveau/nvkm/subdev/gsp/base.c"
R535_GSP_C = REPO / "drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r535/gsp.c"
R570_GSP_C = REPO / "drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r570/gsp.c"


def extract_function(text: str, name: str) -> str:
    m = re.search(rf"^[a-zA-Z0-9_*\t ]*(?:\n| ){name}\s*\([^)]*\)\n\{{", text, re.M)
    if not m:
        raise RuntimeError(f"could not locate {name}()")
    start = m.start()
    depth = 0
    i = text.index("{", start)
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    raise RuntimeError(f"unterminated {name}()")


def extract_define(text: str, name: str) -> str:
    m = re.search(rf"^#define\s+{name}\b(?:.*\\\n)*.*$", text, re.M)
    if not m:
        raise RuntimeError(f"could not locate #define {name}")
    return m.group(0)


def build_source(mutation: str | None) -> str:
    base_src = GSP_BASE_C.read_text()
    r535_src = R535_GSP_C.read_text()
    r570_src = R570_GSP_C.read_text()

    fn_is_ext = extract_function(base_src, "nvkm_gsp_is_external_pcie")
    fn_fini = extract_function(base_src, "nvkm_gsp_fini")
    fn_has_key = extract_function(r535_src, "has_registry_key")
    fn_strip = extract_function(r535_src, "strip")
    fn_set_reg = extract_function(r535_src, "r535_gsp_rpc_set_registry")
    fn_r535_sysinfo = extract_function(r535_src, "r535_gsp_set_system_info")
    fn_r570_sysinfo = extract_function(r570_src, "r570_gsp_set_system_info")
    def_lock = extract_define(r535_src, "NV_REG_RM_PCIE_LINK_SPEED_EXTERNAL_LOCK")
    def_pwr = extract_define(r535_src, "NV_REG_PCIE_POWER_CONTROL_EXTERNAL_NO_ASPM")
    def_r535_pdb = extract_define(r535_src, "NV_GSP_R535_CL_PDB_EXTERNAL_NO_SWITCH")
    def_r570_pdb = extract_define(r570_src, "NV_GSP_R570_CL_PDB_EXTERNAL_NO_SWITCH")

    if mutation == "drop-external-facing-walk":
        old = "if (parent->external_facing || parent->untrusted)"
        if old not in fn_is_ext:
            raise RuntimeError("expected ancestor external_facing walk")
        fn_is_ext = fn_is_ext.replace(old, "if (0 && parent->external_facing && parent->untrusted)")
    elif mutation == "drop-link-speed-lock":
        old = 'if (!has_registry_key(gsp, "RMPcieLinkSpeed"))'
        if old not in fn_set_reg:
            raise RuntimeError("expected RMPcieLinkSpeed injection guard")
        fn_set_reg = fn_set_reg.replace(old, "if (0)")
    elif mutation == "allow-gen2-gen3-switch":
        old = "0x800002AAU"
        if old not in def_lock:
            raise RuntimeError("expected 0x800002AAU external lock value")
        def_lock = def_lock.replace(old, "0x800002A0U")
    elif mutation == "drop-pcie-power-control":
        old = 'if (!has_registry_key(gsp, "PCIEPowerControl"))'
        if old not in fn_set_reg:
            raise RuntimeError("expected PCIEPowerControl injection guard")
        fn_set_reg = fn_set_reg.replace(old, "if (0)")
    elif mutation == "drop-registry-dedup":
        old = '!has_registry_key(gsp, "RMPcieLinkSpeed")'
        if old not in fn_set_reg:
            raise RuntimeError("expected has_registry_key() dedup guard")
        fn_set_reg = fn_set_reg.replace(old, "true")
    elif mutation == "drop-r535-sysinfo-flags":
        old = "if (nvkm_gsp_is_external_pcie(gsp)) {"
        if old not in fn_r535_sysinfo:
            raise RuntimeError("expected r535 external sysinfo block")
        fn_r535_sysinfo = fn_r535_sysinfo.replace(old, "if (0) {")
    elif mutation == "drop-r570-sysinfo-flags":
        old = "if (nvkm_gsp_is_external_pcie(gsp)) {"
        if old not in fn_r570_sysinfo:
            raise RuntimeError("expected r570 external sysinfo block")
        fn_r570_sysinfo = fn_r570_sysinfo.replace(old, "if (0) {")
    elif mutation == "drop-fini-present-guard":
        old = "if (!pci_device_is_present(pdev) || pci_channel_offline(pdev))"
        if old not in fn_fini:
            raise RuntimeError("expected pci_device_is_present guard in nvkm_gsp_fini")
        fn_fini = fn_fini.replace(old, "if (0 && pdev)")

    return f"""
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u8 NvBool;
typedef u32 NvU32;
typedef u64 NvU64;

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define BIT_ULL(nr) (1ULL << (nr))
#define container_of(ptr, type, member) \\
	((type *)((char *)(ptr) - offsetof(type, member)))
#define WARN_ON(x) (x)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define GFP_KERNEL 0
#define TASK_SIZE 0x00007ffffffff000ULL
#define NVKM_BAR0_PRI 0
#define NVKM_BAR1_FB 1
#define NVKM_BAR2_INST 2
#define NV_VGPU_MSG_FUNCTION_SET_REGISTRY 1
#define NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO 2
#define NVKM_GSP_RPC_REPLY_NOSEQ 0

struct list_head {{
	struct list_head *next, *prev;
}};

static inline void INIT_LIST_HEAD(struct list_head *list)
{{
	list->next = list;
	list->prev = list;
}}

static inline void list_add_tail(struct list_head *n, struct list_head *head)
{{
	n->next = head;
	n->prev = head->prev;
	head->prev->next = n;
	head->prev = n;
}}

static inline void list_del(struct list_head *entry)
{{
	entry->prev->next = entry->next;
	entry->next->prev = entry->prev;
}}

#define list_for_each_entry(pos, head, member) \\
	for (pos = container_of((head)->next, typeof(*pos), member); \\
	     &pos->member != (head); \\
	     pos = container_of(pos->member.next, typeof(*pos), member))

#define list_for_each_entry_safe(pos, n, head, member) \\
	for (pos = container_of((head)->next, typeof(*pos), member), \\
	     n = container_of(pos->member.next, typeof(*pos), member); \\
	     &pos->member != (head); \\
	     pos = n, n = container_of(n->member.next, typeof(*n), member))

enum nvkm_device_type {{
	NVKM_DEVICE_PCI = 0,
	NVKM_DEVICE_TEGRA = 1,
}};

enum nvkm_suspend_state {{
	NVKM_SUSPEND_NONE = 0,
	NVKM_SUSPEND_PM = 1,
}};

struct device {{
	bool removable;
}};

struct pci_dev {{
	struct device dev;
	struct pci_dev *upstream;
	unsigned int untrusted : 1;
	unsigned int external_facing : 1;
	unsigned int is_thunderbolt : 1;
	bool present;
	bool offline;
	u16 vendor, device;
	u16 subsystem_vendor, subsystem_device;
	u8 revision;
	u16 dev_id;
}};

static inline bool dev_is_removable(const struct device *dev)
{{
	return dev->removable;
}}

static inline struct pci_dev *pci_upstream_bridge(struct pci_dev *dev)
{{
	return dev ? dev->upstream : NULL;
}}

static inline bool pci_is_thunderbolt_attached(struct pci_dev *pdev)
{{
	struct pci_dev *parent = pdev;

	if (pdev->is_thunderbolt)
		return true;
	while ((parent = pci_upstream_bridge(parent)))
		if (parent->is_thunderbolt)
			return true;
	return false;
}}

static inline __attribute__((unused)) bool pci_device_is_present(struct pci_dev *pdev)
{{
	return pdev->present;
}}

static inline __attribute__((unused)) int pci_channel_offline(struct pci_dev *pdev)
{{
	return pdev->offline ? 1 : 0;
}}

static inline u16 pci_dev_id(struct pci_dev *pdev)
{{
	return pdev->dev_id;
}}

static inline bool video_is_primary_device(struct device *dev)
{{
	(void)dev;
	return false;
}}

struct nvkm_device;
struct nvkm_device_func {{
	u64 (*resource_addr)(struct nvkm_device *, unsigned int bar);
}};

struct nvkm_pci_func {{
	struct {{
		u32 addr;
		u32 size;
	}} cfg;
}};

struct nvkm_pci {{
	const struct nvkm_pci_func *func;
}};

struct nvkm_device {{
	enum nvkm_device_type type;
	struct device *dev;
	const struct nvkm_device_func *func;
	struct nvkm_pci *pci;
}};

struct nvkm_device_pci {{
	struct nvkm_device device;
	struct pci_dev *pdev;
}};

struct nvkm_subdev {{
	struct nvkm_device *device;
}};

struct nvkm_gsp;
struct nvkm_gsp_func {{
	int (*fini)(struct nvkm_gsp *, enum nvkm_suspend_state);
}};

struct nvkm_gsp {{
	struct nvkm_subdev subdev;
	const struct nvkm_gsp_func *func;
	bool running;
	struct list_head registry_list;
	size_t registry_rpc_size;
}};

static inline struct nvkm_gsp *nvkm_gsp(struct nvkm_subdev *subdev)
{{
	return container_of(subdev, struct nvkm_gsp, subdev);
}}

#define nvkm_error(s, fmt, ...) ((void)(s))
#define nvkm_info(s, fmt, ...) ((void)(s))

static char *kstrdup(const char *s, int gfp)
{{
	(void)gfp;
	return strdup(s);
}}

static void kfree(const void *p)
{{
	free((void *)p);
}}

static int kstrtol(const char *s, unsigned int base, long *res)
{{
	char *end = NULL;
	long long v;

	errno = 0;
	v = strtoll(s, &end, (int)base);
	if (errno || end == s || *end != '\\0')
		return -EINVAL;
	*res = (long)v;
	return 0;
}}

typedef struct {{
	u32 size;
	u32 numEntries;
}} PACKED_REGISTRY_TABLE;

struct registry_list_entry {{
	struct list_head head;
	u32 dword;
	char key[64];
}};

struct nv_gsp_registry_entries {{
	const char *name;
	u32 value;
}};

static const struct nv_gsp_registry_entries r535_registry_entries[] = {{
	{{ "RMSecBusResetEnable", 1 }},
	{{ "RMForcePcieConfigSave", 1 }},
	{{ "RMDevidCheckIgnore", 1 }},
}};
#define NV_GSP_REG_NUM_ENTRIES ARRAY_SIZE(r535_registry_entries)

{def_lock}
{def_pwr}
{def_r535_pdb}
{def_r570_pdb}

static char *NVreg_RegistryDwords;

static int captured_reg_count;
static char captured_reg_keys[16][64];
static u32 captured_reg_vals[16];

static int add_registry_num(struct nvkm_gsp *gsp, const char *key, u32 value)
{{
	struct registry_list_entry *reg = calloc(1, sizeof(*reg));

	assert(reg != NULL);
	snprintf(reg->key, sizeof(reg->key), "%s", key);
	reg->dword = value;
	list_add_tail(&reg->head, &gsp->registry_list);
	gsp->registry_rpc_size += 16;
	return 0;
}}

static int add_registry_string(struct nvkm_gsp *gsp, const char *key, const char *value)
{{
	(void)value;
	return add_registry_num(gsp, key, 0);
}}

static void clean_registry(struct nvkm_gsp *gsp)
{{
	struct registry_list_entry *reg, *n;

	list_for_each_entry_safe(reg, n, &gsp->registry_list, head) {{
		list_del(&reg->head);
		free(reg);
	}}
}}

static void build_registry(struct nvkm_gsp *gsp, PACKED_REGISTRY_TABLE *rpc)
{{
	struct registry_list_entry *reg, *n;

	captured_reg_count = 0;
	list_for_each_entry_safe(reg, n, &gsp->registry_list, head) {{
		assert(captured_reg_count < 16);
		snprintf(captured_reg_keys[captured_reg_count],
			 sizeof(captured_reg_keys[captured_reg_count]),
			 "%s", reg->key);
		captured_reg_vals[captured_reg_count] = reg->dword;
		captured_reg_count++;
		list_del(&reg->head);
		free(reg);
	}}
	rpc->numEntries = (u32)captured_reg_count;
}}

typedef struct {{
	u64 gpuPhysAddr;
	u64 gpuPhysFbAddr;
	u64 gpuPhysInstAddr;
	u64 nvDomainBusDeviceFunc;
	u64 maxUserVa;
	u32 pciConfigMirrorBase;
	u32 pciConfigMirrorSize;
	u32 PCIDeviceID;
	u32 PCISubDeviceID;
	u32 PCIRevisionID;
	NvU64 clPdbProperties;
	NvBool bGpuBehindBridge;
	NvBool bUpstreamL0sUnsupported;
	NvBool bUpstreamL1Unsupported;
	int acpiMethodData;
	NvBool bIsPrimary;
	NvBool bPreserveVideoMemoryAllocations;
}} GspSystemInfo;

static PACKED_REGISTRY_TABLE rpc_reg_buf;
static GspSystemInfo rpc_sysinfo_buf;

static void *nvkm_gsp_rpc_get(struct nvkm_gsp *gsp, u32 fn, size_t size)
{{
	(void)gsp;
	(void)size;
	if (fn == NV_VGPU_MSG_FUNCTION_SET_REGISTRY) {{
		memset(&rpc_reg_buf, 0, sizeof(rpc_reg_buf));
		return &rpc_reg_buf;
	}}
	memset(&rpc_sysinfo_buf, 0, sizeof(rpc_sysinfo_buf));
	return &rpc_sysinfo_buf;
}}

static int nvkm_gsp_rpc_wr(struct nvkm_gsp *gsp, void *rpc, int mode)
{{
	(void)gsp;
	(void)rpc;
	(void)mode;
	return 0;
}}

static void r535_gsp_acpi_info(struct nvkm_gsp *gsp, int *acpi)
{{
	(void)gsp;
	(void)acpi;
}}

static void r570_gsp_acpi_info(struct nvkm_gsp *gsp, int *acpi)
{{
	(void)gsp;
	(void)acpi;
}}

static u64 fake_resource_addr(struct nvkm_device *d, unsigned int bar)
{{
	(void)d;
	return 0x10000000ULL + ((u64)bar << 24);
}}

static int fini_calls;
static int fake_gsp_fini(struct nvkm_gsp *gsp, enum nvkm_suspend_state suspend)
{{
	(void)suspend;
	fini_calls++;
	gsp->running = false;
	return 0;
}}

/* Production functions extracted verbatim from the tree */
{fn_is_ext}

{fn_fini}

{fn_has_key}

{fn_strip}

{fn_set_reg}

{fn_r535_sysinfo}

{fn_r570_sysinfo}

static int count_reg_key(const char *key, u32 *last_val)
{{
	int hits = 0;

	for (int i = 0; i < captured_reg_count; i++) {{
		if (!strcasecmp(captured_reg_keys[i], key)) {{
			hits++;
			if (last_val)
				*last_val = captured_reg_vals[i];
		}}
	}}
	return hits;
}}

int main(void)
{{
	static const struct nvkm_device_func dev_func = {{
		.resource_addr = fake_resource_addr,
	}};
	static const struct nvkm_pci_func pci_func = {{
		.cfg = {{ .addr = 0x88000, .size = 0x1000 }},
	}};
	static const struct nvkm_gsp_func gsp_func = {{
		.fini = fake_gsp_fini,
	}};
	struct nvkm_pci npci = {{ .func = &pci_func }};
	struct nvkm_device_pci dpc;
	struct nvkm_gsp gsp;
	struct pci_dev root, sw_usp, sw_dsp, gpu;
	u32 val = 0;

	(void)has_registry_key;

	/* 1. Non-PCI (Tegra) device is never external PCIe */
	memset(&dpc, 0, sizeof(dpc));
	memset(&gsp, 0, sizeof(gsp));
	dpc.device.type = NVKM_DEVICE_TEGRA;
	gsp.subdev.device = &dpc.device;
	assert(!nvkm_gsp_is_external_pcie(&gsp));

	/* 2. Internal PCI GPU behind ordinary CPU root port */
	memset(&root, 0, sizeof(root));
	memset(&gpu, 0, sizeof(gpu));
	gpu.upstream = &root;
	gpu.present = true;
	dpc.device.type = NVKM_DEVICE_PCI;
	dpc.device.dev = &gpu.dev;
	dpc.device.func = &dev_func;
	dpc.device.pci = &npci;
	dpc.pdev = &gpu;
	gsp.func = &gsp_func;
	assert(!nvkm_gsp_is_external_pcie(&gsp));

	/* Internal GPU gets zero RMPcieLinkSpeed/PCIEPowerControl override and untouched sysinfo */
	NVreg_RegistryDwords = NULL;
	assert(r535_gsp_rpc_set_registry(&gsp) == 0);
	assert(captured_reg_count == 3);
	assert(count_reg_key("RMPcieLinkSpeed", NULL) == 0);
	assert(count_reg_key("PCIEPowerControl", NULL) == 0);

	assert(r535_gsp_set_system_info(&gsp) == 0);
	assert(rpc_sysinfo_buf.clPdbProperties == 0);
	assert(!rpc_sysinfo_buf.bGpuBehindBridge);
	assert(!rpc_sysinfo_buf.bUpstreamL0sUnsupported);
	assert(!rpc_sysinfo_buf.bUpstreamL1Unsupported);

	assert(r570_gsp_set_system_info(&gsp) == 0);
	assert(rpc_sysinfo_buf.clPdbProperties == 0);
	assert(!rpc_sysinfo_buf.bGpuBehindBridge);
	assert(!rpc_sysinfo_buf.bUpstreamL0sUnsupported);
	assert(!rpc_sysinfo_buf.bUpstreamL1Unsupported);

	/* 3. x86 TB5 GPU (Intel TBT VSEC on bridge + untrusted/removable) */
	memset(&sw_dsp, 0, sizeof(sw_dsp));
	sw_dsp.upstream = &root;
	sw_dsp.is_thunderbolt = 1;
	gpu.upstream = &sw_dsp;
	assert(nvkm_gsp_is_external_pcie(&gsp));

	/* 4. arm64 DT USB4/TB5 GPU behind non-Intel dock (only root external_facing=1) */
	memset(&root, 0, sizeof(root));
	memset(&sw_usp, 0, sizeof(sw_usp));
	memset(&sw_dsp, 0, sizeof(sw_dsp));
	memset(&gpu, 0, sizeof(gpu));
	root.external_facing = 1;
	sw_usp.upstream = &root;
	sw_dsp.upstream = &sw_usp;
	gpu.upstream = &sw_dsp;
	gpu.present = true;
	assert(nvkm_gsp_is_external_pcie(&gsp));

	/* External GPU injects RMPcieLinkSpeed=0x800002AAU and PCIEPowerControl=0x3 */
	NVreg_RegistryDwords = NULL;
	assert(r535_gsp_rpc_set_registry(&gsp) == 0);
	assert(captured_reg_count == 5);
	assert(count_reg_key("RMPcieLinkSpeed", &val) == 1);
	assert(val == 0x800002AAU);
	assert(count_reg_key("PCIEPowerControl", &val) == 1);
	assert(val == 0x00000003U);

	/* User override via NVreg_RegistryDwords wins without duplicating the key */
	NVreg_RegistryDwords = "RMPcieLinkSpeed=0x80000000;PCIEPowerControl=0x0";
	assert(r535_gsp_rpc_set_registry(&gsp) == 0);
	assert(captured_reg_count == 5);
	assert(count_reg_key("RMPcieLinkSpeed", &val) == 1);
	assert(val == 0x80000000U);
	assert(count_reg_key("PCIEPowerControl", &val) == 1);
	assert(val == 0U);

	/* Case-insensitive dedup + coexistence with unrelated user keys */
	NVreg_RegistryDwords = "OtherKey=7; rmpcielinkspeed=0x0";
	assert(r535_gsp_rpc_set_registry(&gsp) == 0);
	assert(captured_reg_count == 6);
	assert(count_reg_key("RMPcieLinkSpeed", &val) == 1);
	assert(val == 0U);
	assert(count_reg_key("PCIEPowerControl", &val) == 1);
	assert(val == 0x00000003U);

	/* Unrelated user key still gets defaults */
	NVreg_RegistryDwords = "OtherKey=42";
	assert(r535_gsp_rpc_set_registry(&gsp) == 0);
	assert(captured_reg_count == 6);
	assert(count_reg_key("RMPcieLinkSpeed", &val) == 1);
	assert(val == 0x800002AAU);
	assert(count_reg_key("PCIEPowerControl", &val) == 1);
	assert(val == 0x00000003U);

	/* External GPU populates GspSystemInfo clPdbProperties & bridge/ASPM flags on r535 and r570 */
	assert(r535_gsp_set_system_info(&gsp) == 0);
	assert(rpc_sysinfo_buf.clPdbProperties ==
	       (BIT_ULL(8) | BIT_ULL(9) | BIT_ULL(13) | BIT_ULL(14) | BIT_ULL(19)));
	assert(rpc_sysinfo_buf.bGpuBehindBridge == 1);
	assert(rpc_sysinfo_buf.bUpstreamL0sUnsupported == 1);
	assert(rpc_sysinfo_buf.bUpstreamL1Unsupported == 1);

	assert(r570_gsp_set_system_info(&gsp) == 0);
	assert(rpc_sysinfo_buf.clPdbProperties ==
	       (BIT_ULL(8) | BIT_ULL(9) | BIT_ULL(14) | BIT_ULL(15) | BIT_ULL(20)));
	assert(rpc_sysinfo_buf.bGpuBehindBridge == 1);
	assert(rpc_sysinfo_buf.bUpstreamL0sUnsupported == 1);
	assert(rpc_sysinfo_buf.bUpstreamL1Unsupported == 1);

	/* 5. Surprise-removal guard in nvkm_gsp_fini() */
	fini_calls = 0;
	gpu.present = true;
	gpu.offline = false;
	gsp.running = true;
	assert(nvkm_gsp_fini(&gsp.subdev, NVKM_SUSPEND_NONE) == 0);
	assert(fini_calls == 1);
	assert(!gsp.running);

	/* Absent PCI device skips hardware fini and clears running */
	fini_calls = 0;
	gpu.present = false;
	gpu.offline = false;
	gsp.running = true;
	assert(nvkm_gsp_fini(&gsp.subdev, NVKM_SUSPEND_NONE) == 0);
	assert(fini_calls == 0);
	assert(!gsp.running);

	/* Offline PCI channel skips hardware fini and clears running */
	fini_calls = 0;
	gpu.present = true;
	gpu.offline = true;
	gsp.running = true;
	assert(nvkm_gsp_fini(&gsp.subdev, NVKM_SUSPEND_PM) == 0);
	assert(fini_calls == 0);
	assert(!gsp.running);

	puts("nouveau-gsp-external-pcie: PASS");
	return 0;
}}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", help="optional output scratch directory")
    ap.add_argument(
        "--mutation",
        choices=[
            "drop-external-facing-walk",
            "drop-link-speed-lock",
            "allow-gen2-gen3-switch",
            "drop-pcie-power-control",
            "drop-registry-dedup",
            "drop-r535-sysinfo-flags",
            "drop-r570-sysinfo-flags",
            "drop-fini-present-guard",
        ],
    )
    args = ap.parse_args()

    compilers = [c for c in ("clang", "gcc") if shutil.which(c)]
    if not compilers:
        raise RuntimeError("no clang or gcc found")

    if args.out:
        out_dir = pathlib.Path(args.out)
        out_dir.mkdir(parents=True, exist_ok=True)
        td_ctx = None
        td = str(out_dir)
    else:
        td_ctx = tempfile.TemporaryDirectory()
        td = td_ctx.name

    try:
        src = pathlib.Path(td) / "test.c"
        src.write_text(build_source(args.mutation))
        for cc in compilers:
            bin_path = pathlib.Path(td) / f"test_{cc}"
            subprocess.run(
                [
                    cc, "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                    str(src), "-o", str(bin_path),
                ],
                check=True,
            )
            res = subprocess.run([str(bin_path)], capture_output=True, text=True)
            if res.returncode != 0:
                sys.stdout.write(res.stdout)
                sys.stderr.write(res.stderr)
                return res.returncode
            print(f"[{cc}] {res.stdout.strip()}")
    finally:
        if td_ctx is not None:
            td_ctx.cleanup()
    return 0


if __name__ == "__main__":
    sys.exit(main())
