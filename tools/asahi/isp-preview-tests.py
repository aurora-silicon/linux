#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the production firmware version parser with synthetic device descriptions."""
import importlib.util
from pathlib import Path
import subprocess, sys, tempfile
root = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('isp', root/'tools/asahi/isp-tests.py')
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
source = (root/'drivers/media/platform/apple/isp/isp-drv.c').read_text()
header = (root/'drivers/media/platform/apple/isp/isp-drv.h').read_text()
a=header.index('enum isp_firmware_version {'); b=header.index('};',a)+2
preamble = r'''
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint32_t u32;
struct device {void *of_node;};
static int cells=3, bytes=12;
static u32 values[5]={26,6,2};
#define ISP_FW_VERSION_MIN_LEN 3
#define ISP_FW_VERSION_MAX_LEN 5
#define dev_warn(...) ((void)0)
#define dev_info(...) ((void)0)
static void *of_find_property(void *n,const char *p,int *len) {*len=bytes; return bytes<0?NULL:values;}
static int of_property_read_variable_u32_array(void *n,const char *p,u32 *out,int min,int max) {
 if(cells<min || cells>max) return -EINVAL;
 memcpy(out,values,cells*sizeof(u32));return cells;
}
#define CHECK(x) do {if (!(x)) {fprintf(stderr,"failed line %d\n",__LINE__);return 1;}} while(0)
'''
NEWER_CASES = r'''
 CHECK(ver(27,2,0)==ISP_FIRMWARE_V_26_6_2);
 CHECK(ver(26,6,3)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(26,7,0)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(27,0,0)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(27,2,1)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(30,0,0)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(26,5,9)==ISP_FIRMWARE_V_UNKNOWN);
'''
main = r'''
static int ver(u32 a,u32 b,u32 c) {
 struct device dev={0};
 cells=3;bytes=12;values[0]=a;values[1]=b;values[2]=c;
 return isp_read_fw_version(&dev,"apple,firmware-compat");
}
int main(void) {
 struct device dev={0};
 CHECK(ver(12,3,0)==ISP_FIRMWARE_V_12_3);
 CHECK(ver(12,3,1)==ISP_FIRMWARE_V_12_3);
 CHECK(ver(12,3,2)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(12,4,0)==ISP_FIRMWARE_V_12_4);
 CHECK(ver(13,5,0)==ISP_FIRMWARE_V_13_5);
 CHECK(ver(14,7,0)==ISP_FIRMWARE_V_14_7);
 CHECK(ver(26,6,2)==ISP_FIRMWARE_V_26_6_2);
 CHECK(ver(14,6,0)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(26,6,1)==ISP_FIRMWARE_V_UNKNOWN);
 CHECK(ver(11,0,0)==ISP_FIRMWARE_V_UNKNOWN);
NEWER_CASES
 values[0]=26;values[1]=6;values[2]=2;
 for(int n=-1;n<=6;n++) {
  if(n==3)continue;
  cells=n;bytes=n*4;
  CHECK(isp_read_fw_version(&dev,"apple,firmware-compat")==ISP_FIRMWARE_V_UNKNOWN);
 }
 cells=3;bytes=13;CHECK(isp_read_fw_version(&dev,"apple,firmware-compat")==ISP_FIRMWARE_V_UNKNOWN);
 puts("PASS: known versions, 27.2.0 -> 26.6.2 layout, other newer and older versions unknown, missing/truncated/extended cells");
 return 0;
}
'''
code=preamble+header[a:b]+'\n'+mod.function(source,'isp_read_fw_version')+main.replace('NEWER_CASES', NEWER_CASES)
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'test.c').write_text(code)
 subprocess.run(['clang','-std=gnu11','-Werror','-Wno-unused-function','-fsanitize=address,undefined',str(p/'test.c'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)

# 27.3 stays unknown to the generic parser. Only the measured H13 handoff
# should select the newer command layout on this board.
handoff = r'''
#include <assert.h>
typedef uint64_t phys_addr_t;
struct device_node { u32 fw[3], compat[3]; int count; };
struct apple_isp { struct device *dev; bool camera_light, dcp_np; };
static bool board = true, hw = true;
static size_t heap_size = 0x29c000;
static phys_addr_t heap_base = 0xc64000;
static int of_property_count_u32_elems(struct device_node *n, const char *s)
{
    return n->count;
}
static int of_property_read_u32_array(struct device_node *n, const char *s, u32 *v, int count)
{
    memcpy(v, strstr(s, "compat") ? n->compat : n->fw, count * sizeof(*v));
    return 0;
}
static bool of_machine_is_compatible(const char *s)
{
    return board && !strcmp(s, "apple,j314c");
}
static bool of_device_is_compatible(struct device_node *n, const char *s)
{
    return hw && !strcmp(s, "apple,t6000-isp");
}
static int isp_of_region_iova(struct device *dev, const char *name, phys_addr_t *base, size_t *size)
{
    *base = heap_base;
    *size = heap_size;
    return strcmp(name, "heap");
}
#define dev_err_probe(dev, error, ...) (error)
'''
handoff += mod.function(source, 'isp_is_273') + '\n' + mod.function(source, 'isp_j314c_handoff')
handoff += r'''
int main(void)
{
    struct device_node n = { {27,3,0}, {27,3,0}, 3 };
    struct device dev = { &n };
    struct apple_isp isp = { &dev, true, true };

    CHECK(isp_j314c_handoff(&isp) == 1);
    board = false;
    CHECK(isp_j314c_handoff(&isp) == 0);
    board = true;
    n.count = 4;
    CHECK(isp_j314c_handoff(&isp) == 0);
    n.count = 3;
    n.fw[2]++;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    n.fw[2]--;
    n.compat[1]--;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    n.compat[1]++;
    hw = false;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    hw = true;
    isp.camera_light = false;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    isp.camera_light = true;
    isp.dcp_np = false;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    isp.dcp_np = true;
    heap_size++;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    heap_size--;
    heap_base++;
    CHECK(isp_j314c_handoff(&isp) == -EINVAL);
    puts("PASS: J314c 27.3 handoff, firmware pairing, privacy properties and heap");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    (p/'handoff.c').write_text(preamble + handoff)
    subprocess.run(['clang', '-std=gnu11', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', str(p/'handoff.c'), '-o', str(p/'handoff')], check=True)
    subprocess.run([str(p/'handoff')], check=True)
