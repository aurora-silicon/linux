// SPDX-License-Identifier: MIT
/*
 * kept-submits: a test for "kept" GPU submits of the kernel driver drm/aurora.
 *
 * A submit whose input is not ready stays in the backlog of its kernel queue and a kernel worker
 * publishes it later. This program makes many such submits, checks every result in memory, and
 * ends processes while their submits are still kept.
 *
 *   cc -O2 kept-submits.c -o kept-submits -lvulkan
 *   ./kept-submits                 meant to take less than two minutes
 *   ./kept-submits --pressure      the same, part 1 with nearly all memory in use
 *
 * It needs no root, no window and no other file. The last line is "pass", "FAIL", or "NO RESULT"
 * when nothing went wrong but the test could not do all of its work.
 *
 * How a submit gets kept: device A runs a long compute job and signals a shared timeline semaphore.
 * Device B is a second VkDevice, so it has its own GPU address space. The kernel never hands a wait
 * for another address space to the firmware, so every submit of B that waits for A's job is kept
 * until that job ends. A second queue of B waits for submits that are kept themselves.
 *
 * How the program knows: right after vkQueueSubmit2() has returned, the long job must still run.
 * Then its fence was not signalled while the kernel took the submit. Only such submits are counted
 * as kept.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/sync_file.h>
#include <vulkan/vulkan.h>

/*
 * The shaders. Built with: glslangValidator -V --target-env vulkan1.3 -g0
 * Every step computes dst = src * 1664525 + aux + k for each word, so a step that ran too early,
 * twice in a row on the wrong input, or not at all leaves a wrong number.
 *
 *   --- step.comp
 *   #version 450
 *   layout(local_size_x = 64) in;
 *   layout(set = 0, binding = 0, std430) buffer B { uint d[]; };
 *   layout(push_constant) uniform P { uint src, aux, dst, k, reps; };
 *   void main() {
 *      uint i = gl_GlobalInvocationID.x;
 *      uint x = d[src + i], a = d[aux + i] + k;
 *      for (uint r = 0u; r < reps; r++) x = x * 1664525u + a;
 *      d[dst + i] = x;
 *   }
 *
 *   --- band.vert
 *   #version 450
 *   void main() {
 *      vec2 c = vec2((0x32 >> gl_VertexIndex) & 1, (0x2c >> gl_VertexIndex) & 1);
 *      gl_Position = vec4(c.x * 2.0 - 1.0, (c.y + gl_InstanceIndex) * 0.5 - 1.0, 0.0, 1.0);
 *   }
 *
 *   --- step.frag
 *   #version 450
 *   layout(set = 0, binding = 0, std430) buffer B { uint d[]; };
 *   layout(push_constant) uniform P { uint src, aux, dst, k, reps; };
 *   layout(location = 0) out vec4 color;
 *   void main() {
 *      uint i = uint(gl_FragCoord.y) * 32u + uint(gl_FragCoord.x);
 *      uint x = d[src + i] * 1664525u + d[aux + i] + k;
 *      d[dst + i] = x;
 *      color = unpackUnorm4x8(x);
 *   }
 */
static const uint32_t comp_spv[] = {
	0x07230203,0x00010600,0x0008000b,0x0000004b,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0008000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x0000000b,0x00000014,0x00000019,
	0x00060010,0x00000004,0x00000011,0x00000040,0x00000001,0x00000001,0x00040047,0x0000000b,
	0x0000000b,0x0000001c,0x00040047,0x00000011,0x00000006,0x00000004,0x00030047,0x00000012,
	0x00000002,0x00050048,0x00000012,0x00000000,0x00000023,0x00000000,0x00040047,0x00000014,
	0x00000021,0x00000000,0x00040047,0x00000014,0x00000022,0x00000000,0x00030047,0x00000017,
	0x00000002,0x00050048,0x00000017,0x00000000,0x00000023,0x00000000,0x00050048,0x00000017,
	0x00000001,0x00000023,0x00000004,0x00050048,0x00000017,0x00000002,0x00000023,0x00000008,
	0x00050048,0x00000017,0x00000003,0x00000023,0x0000000c,0x00050048,0x00000017,0x00000004,
	0x00000023,0x00000010,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00040015,
	0x00000006,0x00000020,0x00000000,0x00040020,0x00000007,0x00000007,0x00000006,0x00040017,
	0x00000009,0x00000006,0x00000003,0x00040020,0x0000000a,0x00000001,0x00000009,0x0004003b,
	0x0000000a,0x0000000b,0x00000001,0x0004002b,0x00000006,0x0000000c,0x00000000,0x00040020,
	0x0000000d,0x00000001,0x00000006,0x0003001d,0x00000011,0x00000006,0x0003001e,0x00000012,
	0x00000011,0x00040020,0x00000013,0x0000000c,0x00000012,0x0004003b,0x00000013,0x00000014,
	0x0000000c,0x00040015,0x00000015,0x00000020,0x00000001,0x0004002b,0x00000015,0x00000016,
	0x00000000,0x0007001e,0x00000017,0x00000006,0x00000006,0x00000006,0x00000006,0x00000006,
	0x00040020,0x00000018,0x00000009,0x00000017,0x0004003b,0x00000018,0x00000019,0x00000009,
	0x00040020,0x0000001a,0x00000009,0x00000006,0x00040020,0x0000001f,0x0000000c,0x00000006,
	0x0004002b,0x00000015,0x00000023,0x00000001,0x0004002b,0x00000015,0x0000002a,0x00000003,
	0x0004002b,0x00000015,0x00000035,0x00000004,0x00020014,0x00000038,0x0004002b,0x00000006,
	0x0000003b,0x0019660d,0x0004002b,0x00000015,0x00000041,0x00000002,0x0004002b,0x00000006,
	0x00000048,0x00000040,0x0004002b,0x00000006,0x00000049,0x00000001,0x0006002c,0x00000009,
	0x0000004a,0x00000048,0x00000049,0x00000049,0x00050036,0x00000002,0x00000004,0x00000000,
	0x00000003,0x000200f8,0x00000005,0x0004003b,0x00000007,0x00000008,0x00000007,0x0004003b,
	0x00000007,0x00000010,0x00000007,0x0004003b,0x00000007,0x00000022,0x00000007,0x0004003b,
	0x00000007,0x0000002e,0x00000007,0x00050041,0x0000000d,0x0000000e,0x0000000b,0x0000000c,
	0x0004003d,0x00000006,0x0000000f,0x0000000e,0x0003003e,0x00000008,0x0000000f,0x00050041,
	0x0000001a,0x0000001b,0x00000019,0x00000016,0x0004003d,0x00000006,0x0000001c,0x0000001b,
	0x0004003d,0x00000006,0x0000001d,0x00000008,0x00050080,0x00000006,0x0000001e,0x0000001c,
	0x0000001d,0x00060041,0x0000001f,0x00000020,0x00000014,0x00000016,0x0000001e,0x0004003d,
	0x00000006,0x00000021,0x00000020,0x0003003e,0x00000010,0x00000021,0x00050041,0x0000001a,
	0x00000024,0x00000019,0x00000023,0x0004003d,0x00000006,0x00000025,0x00000024,0x0004003d,
	0x00000006,0x00000026,0x00000008,0x00050080,0x00000006,0x00000027,0x00000025,0x00000026,
	0x00060041,0x0000001f,0x00000028,0x00000014,0x00000016,0x00000027,0x0004003d,0x00000006,
	0x00000029,0x00000028,0x00050041,0x0000001a,0x0000002b,0x00000019,0x0000002a,0x0004003d,
	0x00000006,0x0000002c,0x0000002b,0x00050080,0x00000006,0x0000002d,0x00000029,0x0000002c,
	0x0003003e,0x00000022,0x0000002d,0x0003003e,0x0000002e,0x0000000c,0x000200f9,0x0000002f,
	0x000200f8,0x0000002f,0x000400f6,0x00000031,0x00000032,0x00000000,0x000200f9,0x00000033,
	0x000200f8,0x00000033,0x0004003d,0x00000006,0x00000034,0x0000002e,0x00050041,0x0000001a,
	0x00000036,0x00000019,0x00000035,0x0004003d,0x00000006,0x00000037,0x00000036,0x000500b0,
	0x00000038,0x00000039,0x00000034,0x00000037,0x000400fa,0x00000039,0x00000030,0x00000031,
	0x000200f8,0x00000030,0x0004003d,0x00000006,0x0000003a,0x00000010,0x00050084,0x00000006,
	0x0000003c,0x0000003a,0x0000003b,0x0004003d,0x00000006,0x0000003d,0x00000022,0x00050080,
	0x00000006,0x0000003e,0x0000003c,0x0000003d,0x0003003e,0x00000010,0x0000003e,0x000200f9,
	0x00000032,0x000200f8,0x00000032,0x0004003d,0x00000006,0x0000003f,0x0000002e,0x00050080,
	0x00000006,0x00000040,0x0000003f,0x00000023,0x0003003e,0x0000002e,0x00000040,0x000200f9,
	0x0000002f,0x000200f8,0x00000031,0x00050041,0x0000001a,0x00000042,0x00000019,0x00000041,
	0x0004003d,0x00000006,0x00000043,0x00000042,0x0004003d,0x00000006,0x00000044,0x00000008,
	0x00050080,0x00000006,0x00000045,0x00000043,0x00000044,0x0004003d,0x00000006,0x00000046,
	0x00000010,0x00060041,0x0000001f,0x00000047,0x00000014,0x00000016,0x00000045,0x0003003e,
	0x00000047,0x00000046,0x000100fd,0x00010038,
};
static const uint32_t vert_spv[] = {
	0x07230203,0x00010600,0x0008000b,0x00000036,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x0000001f,0x0000002b,
	0x00040047,0x0000000d,0x0000000b,0x0000002a,0x00030047,0x0000001d,0x00000002,0x00050048,
	0x0000001d,0x00000000,0x0000000b,0x00000000,0x00050048,0x0000001d,0x00000001,0x0000000b,
	0x00000001,0x00050048,0x0000001d,0x00000002,0x0000000b,0x00000003,0x00050048,0x0000001d,
	0x00000003,0x0000000b,0x00000004,0x00040047,0x0000002b,0x0000000b,0x0000002b,0x00020013,
	0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,
	0x00000007,0x00000006,0x00000002,0x00040020,0x00000008,0x00000007,0x00000007,0x00040015,
	0x0000000a,0x00000020,0x00000001,0x0004002b,0x0000000a,0x0000000b,0x00000032,0x00040020,
	0x0000000c,0x00000001,0x0000000a,0x0004003b,0x0000000c,0x0000000d,0x00000001,0x0004002b,
	0x0000000a,0x00000010,0x00000001,0x0004002b,0x0000000a,0x00000013,0x0000002c,0x00040017,
	0x00000019,0x00000006,0x00000004,0x00040015,0x0000001a,0x00000020,0x00000000,0x0004002b,
	0x0000001a,0x0000001b,0x00000001,0x0004001c,0x0000001c,0x00000006,0x0000001b,0x0006001e,
	0x0000001d,0x00000019,0x00000006,0x0000001c,0x0000001c,0x00040020,0x0000001e,0x00000003,
	0x0000001d,0x0004003b,0x0000001e,0x0000001f,0x00000003,0x0004002b,0x0000000a,0x00000020,
	0x00000000,0x0004002b,0x0000001a,0x00000021,0x00000000,0x00040020,0x00000022,0x00000007,
	0x00000006,0x0004002b,0x00000006,0x00000025,0x40000000,0x0004002b,0x00000006,0x00000027,
	0x3f800000,0x0004003b,0x0000000c,0x0000002b,0x00000001,0x0004002b,0x00000006,0x0000002f,
	0x3f000000,0x0004002b,0x00000006,0x00000032,0x00000000,0x00040020,0x00000034,0x00000003,
	0x00000019,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,
	0x0004003b,0x00000008,0x00000009,0x00000007,0x0004003d,0x0000000a,0x0000000e,0x0000000d,
	0x000500c3,0x0000000a,0x0000000f,0x0000000b,0x0000000e,0x000500c7,0x0000000a,0x00000011,
	0x0000000f,0x00000010,0x0004006f,0x00000006,0x00000012,0x00000011,0x0004003d,0x0000000a,
	0x00000014,0x0000000d,0x000500c3,0x0000000a,0x00000015,0x00000013,0x00000014,0x000500c7,
	0x0000000a,0x00000016,0x00000015,0x00000010,0x0004006f,0x00000006,0x00000017,0x00000016,
	0x00050050,0x00000007,0x00000018,0x00000012,0x00000017,0x0003003e,0x00000009,0x00000018,
	0x00050041,0x00000022,0x00000023,0x00000009,0x00000021,0x0004003d,0x00000006,0x00000024,
	0x00000023,0x00050085,0x00000006,0x00000026,0x00000024,0x00000025,0x00050083,0x00000006,
	0x00000028,0x00000026,0x00000027,0x00050041,0x00000022,0x00000029,0x00000009,0x0000001b,
	0x0004003d,0x00000006,0x0000002a,0x00000029,0x0004003d,0x0000000a,0x0000002c,0x0000002b,
	0x0004006f,0x00000006,0x0000002d,0x0000002c,0x00050081,0x00000006,0x0000002e,0x0000002a,
	0x0000002d,0x00050085,0x00000006,0x00000030,0x0000002e,0x0000002f,0x00050083,0x00000006,
	0x00000031,0x00000030,0x00000027,0x00070050,0x00000019,0x00000033,0x00000028,0x00000031,
	0x00000032,0x00000027,0x00050041,0x00000034,0x00000035,0x0000001f,0x00000020,0x0003003e,
	0x00000035,0x00000033,0x000100fd,0x00010038,
};
static const uint32_t frag_spv[] = {
	0x07230203,0x00010600,0x0008000b,0x00000044,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0009000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x0000000c,0x0000001d,0x00000022,
	0x00000041,0x00030010,0x00000004,0x00000007,0x00040047,0x0000000c,0x0000000b,0x0000000f,
	0x00040047,0x0000001a,0x00000006,0x00000004,0x00030047,0x0000001b,0x00000002,0x00050048,
	0x0000001b,0x00000000,0x00000023,0x00000000,0x00040047,0x0000001d,0x00000021,0x00000000,
	0x00040047,0x0000001d,0x00000022,0x00000000,0x00030047,0x00000020,0x00000002,0x00050048,
	0x00000020,0x00000000,0x00000023,0x00000000,0x00050048,0x00000020,0x00000001,0x00000023,
	0x00000004,0x00050048,0x00000020,0x00000002,0x00000023,0x00000008,0x00050048,0x00000020,
	0x00000003,0x00000023,0x0000000c,0x00050048,0x00000020,0x00000004,0x00000023,0x00000010,
	0x00040047,0x00000041,0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
	0x00000002,0x00040015,0x00000006,0x00000020,0x00000000,0x00040020,0x00000007,0x00000007,
	0x00000006,0x00030016,0x00000009,0x00000020,0x00040017,0x0000000a,0x00000009,0x00000004,
	0x00040020,0x0000000b,0x00000001,0x0000000a,0x0004003b,0x0000000b,0x0000000c,0x00000001,
	0x0004002b,0x00000006,0x0000000d,0x00000001,0x00040020,0x0000000e,0x00000001,0x00000009,
	0x0004002b,0x00000006,0x00000012,0x00000020,0x0004002b,0x00000006,0x00000014,0x00000000,
	0x0003001d,0x0000001a,0x00000006,0x0003001e,0x0000001b,0x0000001a,0x00040020,0x0000001c,
	0x0000000c,0x0000001b,0x0004003b,0x0000001c,0x0000001d,0x0000000c,0x00040015,0x0000001e,
	0x00000020,0x00000001,0x0004002b,0x0000001e,0x0000001f,0x00000000,0x0007001e,0x00000020,
	0x00000006,0x00000006,0x00000006,0x00000006,0x00000006,0x00040020,0x00000021,0x00000009,
	0x00000020,0x0004003b,0x00000021,0x00000022,0x00000009,0x00040020,0x00000023,0x00000009,
	0x00000006,0x00040020,0x00000028,0x0000000c,0x00000006,0x0004002b,0x00000006,0x0000002b,
	0x0019660d,0x0004002b,0x0000001e,0x0000002d,0x00000001,0x0004002b,0x0000001e,0x00000035,
	0x00000003,0x0004002b,0x0000001e,0x00000039,0x00000002,0x00040020,0x00000040,0x00000003,
	0x0000000a,0x0004003b,0x00000040,0x00000041,0x00000003,0x00050036,0x00000002,0x00000004,
	0x00000000,0x00000003,0x000200f8,0x00000005,0x0004003b,0x00000007,0x00000008,0x00000007,
	0x0004003b,0x00000007,0x00000019,0x00000007,0x00050041,0x0000000e,0x0000000f,0x0000000c,
	0x0000000d,0x0004003d,0x00000009,0x00000010,0x0000000f,0x0004006d,0x00000006,0x00000011,
	0x00000010,0x00050084,0x00000006,0x00000013,0x00000011,0x00000012,0x00050041,0x0000000e,
	0x00000015,0x0000000c,0x00000014,0x0004003d,0x00000009,0x00000016,0x00000015,0x0004006d,
	0x00000006,0x00000017,0x00000016,0x00050080,0x00000006,0x00000018,0x00000013,0x00000017,
	0x0003003e,0x00000008,0x00000018,0x00050041,0x00000023,0x00000024,0x00000022,0x0000001f,
	0x0004003d,0x00000006,0x00000025,0x00000024,0x0004003d,0x00000006,0x00000026,0x00000008,
	0x00050080,0x00000006,0x00000027,0x00000025,0x00000026,0x00060041,0x00000028,0x00000029,
	0x0000001d,0x0000001f,0x00000027,0x0004003d,0x00000006,0x0000002a,0x00000029,0x00050084,
	0x00000006,0x0000002c,0x0000002a,0x0000002b,0x00050041,0x00000023,0x0000002e,0x00000022,
	0x0000002d,0x0004003d,0x00000006,0x0000002f,0x0000002e,0x0004003d,0x00000006,0x00000030,
	0x00000008,0x00050080,0x00000006,0x00000031,0x0000002f,0x00000030,0x00060041,0x00000028,
	0x00000032,0x0000001d,0x0000001f,0x00000031,0x0004003d,0x00000006,0x00000033,0x00000032,
	0x00050080,0x00000006,0x00000034,0x0000002c,0x00000033,0x00050041,0x00000023,0x00000036,
	0x00000022,0x00000035,0x0004003d,0x00000006,0x00000037,0x00000036,0x00050080,0x00000006,
	0x00000038,0x00000034,0x00000037,0x0003003e,0x00000019,0x00000038,0x00050041,0x00000023,
	0x0000003a,0x00000022,0x00000039,0x0004003d,0x00000006,0x0000003b,0x0000003a,0x0004003d,
	0x00000006,0x0000003c,0x00000008,0x00050080,0x00000006,0x0000003d,0x0000003b,0x0000003c,
	0x0004003d,0x00000006,0x0000003e,0x00000019,0x00060041,0x00000028,0x0000003f,0x0000001d,
	0x0000001f,0x0000003d,0x0003003e,0x0000003f,0x0000003e,0x0004003d,0x00000006,0x00000042,
	0x00000019,0x0006000c,0x0000000a,0x00000043,0x00000001,0x00000040,0x00000042,0x0003003e,
	0x00000041,0x00000043,0x000100fd,0x00010038,
};

#define VERSION "3"

enum {
	MUL = 1664525,
	SIDE = 32,			/* a render covers SIDE x SIDE pixels, one word each */
	WORDS = SIDE * SIDE,
	SLOTS = 33,			/* renders in a batch: one more than the kernel's 32 */
	R_IN = 0, R_AUX, R_A, R_B, R_SLOT,
	REGIONS = R_SLOT + SLOTS,
	MAX_COMMANDS = 64,
	HOLD_WORDS = 65536,
	HOLD_STEPS = 4,			/* even, so that the result is back in the first region */
	HOLD_MS = 60,			/* length of one long job; the kernel's hang limits are 2000 and more */
	WAIT_MS = 15000,		/* a submit that takes longer counts as a timeout */
	STALL_MS = 40000,		/* a process without progress for so long is ended */
	PART1_MS = 75000,		/* part 1 stops here even if rounds are left */
	MAX_RESTARTS = 5,
	MAX_PRESS = 6,
};

/* Exit codes of the child processes. */
enum { END_OK = 0, END_SETUP = 2, END_LOST = 3, END_TIMEOUT = 4, END_WRONG = 5 };

struct push { uint32_t src, aux, dst, k, reps; };

/*
 * The submits of one round. Queue 0 waits for the long job, queue 1 for the submit `from`. A submit
 * is `batch` renders that do not depend on each other, then `chain` steps that do, compute and render
 * in turn. Mesa cannot merge two neighbours of a chain, as they run on different engines.
 */
struct shape { int queue, from; bool render_first; int batch, chain; };
static const struct shape shapes[] = {
	{ 0, -1, false,     0,  1 },	/* one compute job */
	{ 0, -1, true,      0,  1 },	/* one render */
	{ 0, -1, false,     0, 35 },
	{ 0, -1, false, SLOTS, 11 },	/* 44 commands */
	{ 0, -1, false,     0, 64 },
	{ 0, -1, false, SLOTS, 31 },	/* 64 commands */
	{ 1,  0, false,     0,  1 },
	{ 1,  1, true,      0,  1 },
	{ 1,  2, false,     0, 44 },
	{ 1,  3, false, SLOTS,  2 },	/* 35 commands */
	{ 1,  4, false,     0, 64 },
	{ 1,  5, false, SLOTS, 31 },
};
enum { JOBS = sizeof(shapes) / sizeof(shapes[0]), CHECK_JOBS = 3 };

/* Written by the child processes, read by the main process. */
static struct shared {
	char why[256];			/* why a child gave up */
	char chip[256], driver[256], drm[64];
	_Atomic int queues;
	_Atomic unsigned beat;		/* changes while a child makes progress */

	_Atomic int ready, go;		/* part 1 */
	_Atomic int64_t part1_end;
	_Atomic int round;
	_Atomic unsigned hold_ms;
	_Atomic unsigned submits, kept_wait, kept_input, correct, wrong, enomem, lost, other, skipped,
			 timeouts, carried, hold_refused;
	char first[256];		/* the first bad result */

	_Atomic uint64_t req, req_ms, hold_seq, hold_val, hold_done, hold_idle;	/* part 2 */
	_Atomic int64_t hold_end;
	_Atomic unsigned hold_wrong;
	_Atomic int v_state, v_kept;
	_Atomic int64_t v_end;

	_Atomic int full[MAX_PRESS];	/* memory pressure */
} *sh;

static bool any_driver;
static int max_rounds = 200;
static pid_t main_pid;
static volatile sig_atomic_t stopped;

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static int64_t now_ms(void) { return now_us() / 1000; }

static void sleep_us(long us)
{
	struct timespec t = { us / 1000000, us % 1000000 * 1000 };

	nanosleep(&t, NULL);
}

/* ---- Child processes: Vulkan ---- */

__attribute__((noreturn, format(printf, 2, 3)))
static void give_up(int code, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(sh->why, sizeof(sh->why), fmt, ap);
	va_end(ap);
	_exit(code);
}

static void must(VkResult r, const char *what)
{
	if (r == VK_SUCCESS)
		return;
	if (r == VK_ERROR_DEVICE_LOST) {
		sh->lost++;
		give_up(END_LOST, "%s: device lost", what);
	}
	give_up(END_SETUP, "%s failed: VkResult %d%s", what, r,
		r == VK_ERROR_OUT_OF_HOST_MEMORY ? " (out of memory)" : "");
}
#define MUST(call) must((call), #call)

struct gpu {
	VkInstance inst;
	VkPhysicalDevice pd;
	VkPhysicalDeviceMemoryProperties mem;
	uint32_t family, queues;
	bool sync_fd;			/* fences can be exported as sync files */
};

struct dev {
	const struct gpu *gpu;
	VkDevice d;
	VkQueue q[2];
	VkCommandPool pool;
	VkDescriptorSetLayout dsl;
	VkDescriptorPool dpool;
	VkPipelineLayout layout;
	VkPipeline comp, gfx;
	PFN_vkGetFenceFdKHR get_fence_fd;
	PFN_vkGetSemaphoreFdKHR get_sem_fd;
	PFN_vkImportSemaphoreFdKHR import_sem_fd;
};

struct buf { VkBuffer b; uint32_t *p; VkDescriptorSet set; };

static bool has_extension(VkPhysicalDevice pd, const char *name)
{
	uint32_t n = 0;
	VkExtensionProperties *e;
	bool found = false;

	if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || !n)
		return false;
	e = calloc(n, sizeof(*e));
	if (e && vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) >= 0)
		for (uint32_t i = 0; i < n; i++)
			found |= !strcmp(e[i].extensionName, name);
	free(e);
	return found;
}

/* The name of the kernel driver behind a render node: DRM_IOCTL_VERSION, without libdrm. */
static void drm_driver_name(int64_t minor, char *out, size_t size)
{
	struct {
		int major, minor, patch;
		size_t name_len;
		char *name;
		size_t date_len;
		char *date;
		size_t desc_len;
		char *desc;
	} v = { .name_len = size - 1, .name = out };
	char path[64];
	int fd;

	memset(out, 0, size);
	snprintf(path, sizeof(path), "/dev/dri/renderD%d", (int)minor);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	if (ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, 'd', 0, sizeof(v)), &v))
		out[0] = 0;
	close(fd);
}

/* Picks the GPU. With `report` it also writes down what it is. */
static void gpu_open(struct gpu *g, bool report)
{
	const VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "kept-submits",
		.apiVersion = VK_API_VERSION_1_3,
	};
	const VkInstanceCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app,
	};
	VkPhysicalDevice list[16];
	uint32_t n = 16;
	bool aurora = false;

	memset(g, 0, sizeof(*g));
	MUST(vkCreateInstance(&ici, NULL, &g->inst));
	if (vkEnumeratePhysicalDevices(g->inst, &n, list) < 0 || !n)
		give_up(END_SETUP, "Vulkan finds no GPU");
	for (uint32_t i = 0; i < n && !aurora; i++) {
		VkPhysicalDeviceDrmPropertiesEXT drm = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
		};
		VkPhysicalDeviceDriverProperties drv = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
		};
		VkPhysicalDeviceProperties2 p = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
			.pNext = &drv,
		};
		char name[64] = "";

		vkGetPhysicalDeviceProperties(list[i], &p.properties);
		if (p.properties.apiVersion < VK_API_VERSION_1_3)
			continue;
		if (has_extension(list[i], VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
			drv.pNext = &drm;
		vkGetPhysicalDeviceProperties2(list[i], &p);
		if (drm.hasRender)
			drm_driver_name(drm.renderMinor, name, sizeof(name));
		aurora = !strcmp(name, "aurora-agx");
		if (g->pd && !aurora)
			continue;
		g->pd = list[i];
		if (report) {
			snprintf(sh->chip, sizeof(sh->chip), "%s", p.properties.deviceName);
			snprintf(sh->driver, sizeof(sh->driver), "%.60s %.180s", drv.driverName,
				 drv.driverInfo);
			snprintf(sh->drm, sizeof(sh->drm), "%s", name);
		}
	}
	if (!g->pd)
		give_up(END_SETUP, "no GPU with Vulkan 1.3");
	if (!aurora && !any_driver)
		give_up(END_SETUP, "this GPU is not driven by drm/aurora");

	VkQueueFamilyProperties fam[16];
	uint32_t nf = 16;

	vkGetPhysicalDeviceQueueFamilyProperties(g->pd, &nf, fam);
	for (uint32_t i = 0; i < nf && !g->queues; i++) {
		const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;

		if ((fam[i].queueFlags & need) == need) {
			g->family = i;
			g->queues = fam[i].queueCount > 1 ? 2 : 1;
		}
	}
	if (!g->queues)
		give_up(END_SETUP, "no queue for graphics and compute");
	vkGetPhysicalDeviceMemoryProperties(g->pd, &g->mem);

	const VkPhysicalDeviceExternalFenceInfo fi = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
		.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
	};
	VkExternalFenceProperties fp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES };

	vkGetPhysicalDeviceExternalFenceProperties(g->pd, &fi, &fp);
	g->sync_fd = (fp.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT) &&
		     has_extension(g->pd, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);

	const VkSemaphoreTypeCreateInfo tl = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
		.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
	};
	const VkPhysicalDeviceExternalSemaphoreInfo si = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
		.pNext = &tl,
		.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	const VkExternalSemaphoreFeatureFlags both = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
						     VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
	VkExternalSemaphoreProperties sp = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
	};

	vkGetPhysicalDeviceExternalSemaphoreProperties(g->pd, &si, &sp);
	if ((sp.externalSemaphoreFeatures & both) != both ||
	    !has_extension(g->pd, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME))
		give_up(END_SETUP, "timeline semaphores cannot be shared between devices");
	if (report)
		sh->queues = g->queues;
}

static VkShaderModule shader(VkDevice d, const uint32_t *code, size_t size)
{
	const VkShaderModuleCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = size,
		.pCode = code,
	};
	VkShaderModule m;

	MUST(vkCreateShaderModule(d, &ci, NULL, &m));
	return m;
}

static void dev_open(struct dev *d, const struct gpu *g)
{
	VkPhysicalDeviceVulkan13Features f13 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
	};
	VkPhysicalDeviceVulkan12Features f12 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
		.pNext = &f13,
	};
	VkPhysicalDeviceFeatures2 f = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
		.pNext = &f12,
	};

	memset(d, 0, sizeof(*d));
	d->gpu = g;
	vkGetPhysicalDeviceFeatures2(g->pd, &f);
	if (!f13.synchronization2 || !f13.dynamicRendering || !f12.timelineSemaphore ||
	    !f.features.fragmentStoresAndAtomics)
		give_up(END_SETUP, "the Vulkan driver lacks a feature this test needs");
	/* Enable these four and nothing else. */
	f13 = (VkPhysicalDeviceVulkan13Features){
		.sType = f13.sType, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE,
	};
	f12 = (VkPhysicalDeviceVulkan12Features){
		.sType = f12.sType, .pNext = &f13, .timelineSemaphore = VK_TRUE,
	};
	f.features = (VkPhysicalDeviceFeatures){ .fragmentStoresAndAtomics = VK_TRUE };

	const float prio[2] = { 0.5f, 0.5f };
	const VkDeviceQueueCreateInfo qci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = g->family,
		.queueCount = g->queues,
		.pQueuePriorities = prio,
	};
	const char *ext[] = {
		VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
		VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
	};
	const VkDeviceCreateInfo dci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pNext = &f,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &qci,
		.enabledExtensionCount = g->sync_fd ? 2 : 1,
		.ppEnabledExtensionNames = ext,
	};

	MUST(vkCreateDevice(g->pd, &dci, NULL, &d->d));
	vkGetDeviceQueue(d->d, g->family, 0, &d->q[0]);
	vkGetDeviceQueue(d->d, g->family, g->queues - 1, &d->q[1]);
	d->get_fence_fd = (PFN_vkGetFenceFdKHR)vkGetDeviceProcAddr(d->d, "vkGetFenceFdKHR");
	d->get_sem_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(d->d, "vkGetSemaphoreFdKHR");
	d->import_sem_fd =
		(PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(d->d, "vkImportSemaphoreFdKHR");
	if (!d->get_sem_fd || !d->import_sem_fd || (g->sync_fd && !d->get_fence_fd))
		give_up(END_SETUP, "a Vulkan entry point is missing");

	const VkCommandPoolCreateInfo pci = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = g->family,
	};
	const VkDescriptorSetLayoutBinding bind = {
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.descriptorCount = 1,
		.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
	};
	const VkDescriptorSetLayoutCreateInfo dsl = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.bindingCount = 1,
		.pBindings = &bind,
	};
	const VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
	const VkDescriptorPoolCreateInfo dpci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = 1,
		.poolSizeCount = 1,
		.pPoolSizes = &dps,
	};

	MUST(vkCreateCommandPool(d->d, &pci, NULL, &d->pool));
	MUST(vkCreateDescriptorSetLayout(d->d, &dsl, NULL, &d->dsl));
	MUST(vkCreateDescriptorPool(d->d, &dpci, NULL, &d->dpool));

	const VkPushConstantRange range = {
		.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		.size = sizeof(struct push),
	};
	const VkPipelineLayoutCreateInfo plci = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1,
		.pSetLayouts = &d->dsl,
		.pushConstantRangeCount = 1,
		.pPushConstantRanges = &range,
	};

	MUST(vkCreatePipelineLayout(d->d, &plci, NULL, &d->layout));

	const VkComputePipelineCreateInfo cpci = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_COMPUTE_BIT,
			.module = shader(d->d, comp_spv, sizeof(comp_spv)),
			.pName = "main",
		},
		.layout = d->layout,
	};

	MUST(vkCreateComputePipelines(d->d, VK_NULL_HANDLE, 1, &cpci, NULL, &d->comp));

	const VkPipelineShaderStageCreateInfo stages[2] = {
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_VERTEX_BIT,
			.module = shader(d->d, vert_spv, sizeof(vert_spv)),
			.pName = "main",
		}, {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
			.module = shader(d->d, frag_spv, sizeof(frag_spv)),
			.pName = "main",
		},
	};
	const VkPipelineVertexInputStateCreateInfo vi = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};
	const VkPipelineInputAssemblyStateCreateInfo ia = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};
	const VkViewport vp = { 0, 0, SIDE, SIDE, 0, 1 };
	const VkRect2D area = { { 0, 0 }, { SIDE, SIDE } };
	const VkPipelineViewportStateCreateInfo vps = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1, .pViewports = &vp,
		.scissorCount = 1, .pScissors = &area,
	};
	const VkPipelineRasterizationStateCreateInfo rs = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE,
		.lineWidth = 1,
	};
	const VkPipelineMultisampleStateCreateInfo ms = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};
	const VkPipelineColorBlendAttachmentState att = { .colorWriteMask = 0xf };
	const VkPipelineColorBlendStateCreateInfo cb = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &att,
	};
	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	const VkPipelineRenderingCreateInfo ri = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount = 1,
		.pColorAttachmentFormats = &format,
	};
	const VkGraphicsPipelineCreateInfo gpci = {
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.pNext = &ri,
		.stageCount = 2,
		.pStages = stages,
		.pVertexInputState = &vi,
		.pInputAssemblyState = &ia,
		.pViewportState = &vps,
		.pRasterizationState = &rs,
		.pMultisampleState = &ms,
		.pColorBlendState = &cb,
		.layout = d->layout,
	};

	MUST(vkCreateGraphicsPipelines(d->d, VK_NULL_HANDLE, 1, &gpci, NULL, &d->gfx));
}

static VkDeviceMemory mem_alloc(const struct dev *d, VkMemoryRequirements req,
				VkMemoryPropertyFlags want, VkMemoryPropertyFlags need)
{
	const VkPhysicalDeviceMemoryProperties *mp = &d->gpu->mem;
	VkMemoryAllocateInfo ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = req.size,
		.memoryTypeIndex = UINT32_MAX,
	};
	VkDeviceMemory m;

	for (int pass = 0; pass < 2 && ai.memoryTypeIndex == UINT32_MAX; pass++)
		for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
			const VkMemoryPropertyFlags f = pass ? need : want;

			if ((req.memoryTypeBits >> i & 1) &&
			    (mp->memoryTypes[i].propertyFlags & f) == f) {
				ai.memoryTypeIndex = i;
				break;
			}
		}
	if (ai.memoryTypeIndex == UINT32_MAX)
		give_up(END_SETUP, "no fitting memory type");
	MUST(vkAllocateMemory(d->d, &ai, NULL, &m));
	return m;
}

static void buf_make(const struct dev *d, struct buf *b, size_t words)
{
	const VkBufferCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = words * 4,
		.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
	};
	const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
					   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	const VkDescriptorSetAllocateInfo ai = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = d->dpool,
		.descriptorSetCount = 1,
		.pSetLayouts = &d->dsl,
	};
	VkMemoryRequirements req;
	VkDeviceMemory m;
	void *p;

	MUST(vkCreateBuffer(d->d, &ci, NULL, &b->b));
	vkGetBufferMemoryRequirements(d->d, b->b, &req);
	m = mem_alloc(d, req, need | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, need);
	MUST(vkBindBufferMemory(d->d, b->b, m, 0));
	MUST(vkMapMemory(d->d, m, 0, VK_WHOLE_SIZE, 0, &p));
	b->p = p;
	MUST(vkAllocateDescriptorSets(d->d, &ai, &b->set));

	const VkDescriptorBufferInfo bi = { b->b, 0, VK_WHOLE_SIZE };
	const VkWriteDescriptorSet w = {
		.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		.dstSet = b->set,
		.descriptorCount = 1,
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.pBufferInfo = &bi,
	};

	vkUpdateDescriptorSets(d->d, 1, &w, 0, NULL);
}

static VkCommandBuffer cmd_make(const struct dev *d)
{
	const VkCommandBufferAllocateInfo ai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = d->pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	VkCommandBuffer c;

	MUST(vkAllocateCommandBuffers(d->d, &ai, &c));
	return c;
}

static VkResult cmd_begin(VkCommandBuffer c, VkCommandBufferUsageFlags flags)
{
	const VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = flags,
	};

	return vkBeginCommandBuffer(c, &bi);
}

static VkSemaphore timeline_make(const struct dev *d, bool shared)
{
	const VkExportSemaphoreCreateInfo ex = {
		.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	const VkSemaphoreTypeCreateInfo type = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
		.pNext = shared ? &ex : NULL,
		.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
	};
	const VkSemaphoreCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
		.pNext = &type,
	};
	VkSemaphore s;

	MUST(vkCreateSemaphore(d->d, &ci, NULL, &s));
	return s;
}

/* Takes over `fd`. */
static VkSemaphore timeline_import(const struct dev *d, int fd)
{
	VkSemaphore s = timeline_make(d, false);
	const VkImportSemaphoreFdInfoKHR ii = {
		.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
		.semaphore = s,
		.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
		.fd = fd,
	};

	MUST(d->import_sem_fd(d->d, &ii));
	return s;
}

static VkFence fence_make(const struct dev *d)
{
	const VkExportFenceCreateInfo ex = {
		.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
	};
	const VkFenceCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
		.pNext = d->gpu->sync_fd ? &ex : NULL,
	};
	VkFence f;

	MUST(vkCreateFence(d->d, &ci, NULL, &f));
	return f;
}

static bool reached(const struct dev *d, VkSemaphore s, uint64_t val)
{
	uint64_t v = 0;

	MUST(vkGetSemaphoreCounterValue(d->d, s, &v));
	return v >= val;
}

static VkResult submit(const struct dev *d, int q, VkCommandBuffer c, VkSemaphore wait, uint64_t wv,
		       VkSemaphore sig, uint64_t sv, VkFence fence)
{
	const VkSemaphoreSubmitInfo w = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
		.semaphore = wait, .value = wv,
		.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
	};
	const VkSemaphoreSubmitInfo s = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
		.semaphore = sig, .value = sv,
		.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
	};
	const VkCommandBufferSubmitInfo ci = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
		.commandBuffer = c,
	};
	const VkSubmitInfo2 si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
		.waitSemaphoreInfoCount = wait != VK_NULL_HANDLE,
		.pWaitSemaphoreInfos = &w,
		.commandBufferInfoCount = 1,
		.pCommandBufferInfos = &ci,
		.signalSemaphoreInfoCount = sig != VK_NULL_HANDLE,
		.pSignalSemaphoreInfos = &s,
	};

	return vkQueueSubmit2(d->q[q], 1, &si, fence);
}

static void barrier(VkCommandBuffer c, VkPipelineStageFlags2 from, VkPipelineStageFlags2 to)
{
	const bool host = to == VK_PIPELINE_STAGE_2_HOST_BIT;
	const VkMemoryBarrier2 mb = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
		.srcStageMask = from,
		.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		.dstStageMask = to,
		.dstAccessMask = host ? VK_ACCESS_2_HOST_READ_BIT
				      : VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
					VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	};
	const VkDependencyInfo di = {
		.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
		.memoryBarrierCount = 1,
		.pMemoryBarriers = &mb,
	};

	vkCmdPipelineBarrier2(c, &di);
}

static void push(const struct dev *d, VkCommandBuffer c, struct push p)
{
	vkCmdPushConstants(c, d->layout, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
			   sizeof(p), &p);
}

/* ---- The long job on device A ---- */

struct hold {
	struct dev d;
	struct buf b;			/* regions: numbers, numbers, aux */
	VkCommandBuffer c;
	VkSemaphore tl;
	VkFence fence;
	int fd;				/* sync file of the last long job, or -1 */
	uint32_t reps, most;
	int64_t us;			/* the shortest measured length of one long job */
	uint64_t val;
	bool dirty;			/* must be recorded again */
};

static uint32_t hold_word(uint32_t region, uint32_t i)
{
	return region == 1 ? 0xdeadbeef : (i + 1) * (region ? 2654435761u : 40503u);
}

static VkResult hold_record(struct hold *h)
{
	const VkPipelineStageFlags2 cs = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	VkResult r = cmd_begin(h->c, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);

	h->dirty = true;
	if (r != VK_SUCCESS)
		return r;
	vkCmdBindPipeline(h->c, VK_PIPELINE_BIND_POINT_COMPUTE, h->d.comp);
	vkCmdBindDescriptorSets(h->c, VK_PIPELINE_BIND_POINT_COMPUTE, h->d.layout, 0, 1, &h->b.set, 0,
				NULL);
	for (uint32_t s = 0; s < HOLD_STEPS; s++) {
		/* The first barrier orders it after the same job submitted before. */
		barrier(h->c, cs, cs);
		push(&h->d, h->c, (struct push){ .src = (s & 1) * HOLD_WORDS,
						 .aux = 2 * HOLD_WORDS,
						 .dst = (~s & 1) * HOLD_WORDS,
						 .k = s, .reps = h->reps });
		vkCmdDispatch(h->c, HOLD_WORDS / 64, 1, 1);
	}
	barrier(h->c, cs, VK_PIPELINE_STAGE_2_HOST_BIT);
	r = vkEndCommandBuffer(h->c);
	h->dirty = r != VK_SUCCESS;
	return r;
}

/* Starts `n` long jobs in a row. The last one signals the next value of the timeline. */
static VkResult hold_submit(struct hold *h, int n)
{
	for (uint32_t i = 0; i < 2 * HOLD_WORDS; i++)
		h->b.p[i] = hold_word(i / HOLD_WORDS, i % HOLD_WORDS);
	if (h->fd >= 0)
		close(h->fd);
	h->fd = -1;
	for (int i = 0; i < n; i++) {
		const bool last = i == n - 1;
		const VkResult r = submit(&h->d, 0, h->c, VK_NULL_HANDLE, 0,
					  last ? h->tl : VK_NULL_HANDLE, h->val + 1,
					  last && h->d.gpu->sync_fd ? h->fence : VK_NULL_HANDLE);

		if (r != VK_SUCCESS)
			return r;
	}
	h->val++;
	if (h->d.gpu->sync_fd) {
		const VkFenceGetFdInfoKHR gi = {
			.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
			.fence = h->fence,
			.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
		};

		MUST(h->d.get_fence_fd(h->d.d, &gi, &h->fd));
	}
	return VK_SUCCESS;
}

static bool wait_values(const struct dev *d, const VkSemaphore *s, const uint64_t *v, uint32_t n,
			int64_t ms)
{
	const VkSemaphoreWaitInfo wi = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
		.semaphoreCount = n, .pSemaphores = s, .pValues = v,
	};
	VkResult r;

	if (!n)
		return true;
	r = vkWaitSemaphores(d->d, &wi, (uint64_t)(ms > 0 ? ms : 0) * 1000000);
	if (r != VK_TIMEOUT)
		must(r, "vkWaitSemaphores");
	return r == VK_SUCCESS;
}

/* True while the GPU still works on the long job. */
static bool hold_runs(const struct hold *h)
{
	struct pollfd p = { .fd = h->fd, .events = POLLIN };

	if (h->d.gpu->sync_fd && (h->fd < 0 || poll(&p, 1, 0) != 0))
		return false;
	return !reached(&h->d, h->tl, h->val);
}

static bool hold_right(const struct hold *h, int n)
{
	/* reps steps of x = x * MUL + c are x = x * m + c * a. */
	uint32_t m = 1, a = 0, pm = MUL, pa = 1;

	for (uint32_t r = h->reps; r; r >>= 1) {
		if (r & 1) {
			a = a * pm + pa;
			m *= pm;
		}
		pa = pa * pm + pa;
		pm *= pm;
	}
	for (uint32_t i = 0; i < HOLD_WORDS; i++) {
		uint32_t x = hold_word(0, i);

		for (int s = 0; s < n * HOLD_STEPS; s++)
			x = x * m + (hold_word(2, i) + s % HOLD_STEPS) * a;
		if (h->b.p[i] != x)
			return false;
	}
	return true;
}

/* The number of long jobs in a row that take at least `ms`. */
static int hold_count(const struct hold *h, int64_t ms)
{
	const int64_t n = (ms * 1000 + h->us - 1) / h->us;

	return n < 64 ? (int)n : 64;
}

static void hold_open(struct hold *h, const struct gpu *g)
{
	int64_t us = 0;
	int good = 0;

	memset(h, 0, sizeof(*h));
	h->fd = -1;
	dev_open(&h->d, g);
	buf_make(&h->d, &h->b, 3 * HOLD_WORDS);
	for (uint32_t i = 0; i < HOLD_WORDS; i++)
		h->b.p[2 * HOLD_WORDS + i] = hold_word(2, i);
	h->c = cmd_make(&h->d);
	h->tl = timeline_make(&h->d, true);
	h->fence = fence_make(&h->d);
	/*
	 * Find the number of repetitions that takes about HOLD_MS. The GPU clock may still rise, so
	 * only a length that three runs in a row have counts.
	 */
	h->reps = 256;
	for (int i = 0; i < 24; i++) {
		const int64_t t = now_us();

		MUST(hold_record(h));
		MUST(hold_submit(h, 1));
		if (!wait_values(&h->d, &h->tl, &h->val, 1, WAIT_MS))
			give_up(END_TIMEOUT, "a compute job without any wait does not end");
		us = now_us() - t;
		if (!hold_right(h, 1))
			give_up(END_WRONG, "a compute job without any wait gives a wrong result");
		sh->beat++;
		if (!good || us < h->us)	/* the shortest: a busy desktop only adds time */
			h->us = us > 0 ? us : 1;
		if (us >= HOLD_MS * 700) {
			if (++good == 3)
				break;
			continue;
		}
		good = 0;

		int64_t f = HOLD_MS * 1000 / (us ? us : 1);

		f = f < 2 ? 2 : f > 16 ? 16 : f;
		if (h->reps * f > INT32_MAX)
			break;
		h->reps *= f;
	}
	h->most = h->reps < INT32_MAX / 4 ? h->reps * 4 : INT32_MAX;
	MUST(hold_record(h));
}

static int timeline_export(const struct hold *h)
{
	const VkSemaphoreGetFdInfoKHR gi = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
		.semaphore = h->tl,
		.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	int fd = -1;

	MUST(h->d.get_sem_fd(h->d.d, &gi, &fd));
	return fd;
}

/* ---- The submits that get kept, on device B ---- */

struct job {
	VkCommandBuffer c;
	VkSemaphore tl;
	VkFence fence;
	int fd;				/* sync file of the submit; -1: ended */
	bool by_fence;			/* no sync file, wait for the VkFence */
	bool sent, failed;
	bool error;			/* ended with ENOMEM, maybe that of an earlier submit */
};

struct step { bool render, barrier; int src, aux, dst; };	/* src -1: the input of the job */

/* What one job has in memory when all went well. */
static uint32_t want[JOBS][REGIONS][WORDS];

static struct step step_of(const struct shape *s, int i)
{
	const int c = i - s->batch;

	if (c < 0)
		return (struct step){ true, c == -1, -1, R_AUX, R_SLOT + i };
	return (struct step){
		.render = (c & 1) != s->render_first,
		.barrier = true,
		.src = !c ? -1 : c & 1 ? R_A : R_B,
		.aux = s->batch ? R_SLOT + c % s->batch : R_AUX,
		.dst = c & 1 ? R_B : R_A,
	};
}

static int result_region(const struct shape *s) { return s->chain & 1 ? R_A : R_B; }

static int commands(const struct shape *s) { return s->batch + s->chain; }

/* The job and region a step reads. */
static int src_region(int j, int src)
{
	const int from = shapes[j].from;

	if (src >= 0)
		return j * REGIONS + src;
	return from < 0 ? j * REGIONS + R_IN : from * REGIONS + result_region(&shapes[from]);
}

static uint32_t step_k(int j, int i) { return j * 1000 + i + 1; }

static void job_record(const struct dev *d, const struct buf *b, struct job *job, int j)
{
	const VkPipelineStageFlags2 both = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
					   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
	const VkRect2D area = { { 0, 0 }, { SIDE, SIDE } };
	const struct shape *s = &shapes[j];
	VkImageView view[MAX_COMMANDS];
	int renders = 0, next = 0;

	for (int i = 0; i < commands(s); i++)
		renders += step_of(s, i).render;
	MUST(cmd_begin(job->c, 0));
	vkCmdBindDescriptorSets(job->c, VK_PIPELINE_BIND_POINT_COMPUTE, d->layout, 0, 1, &b->set, 0,
				NULL);
	if (renders) {
		const VkImageCreateInfo ici = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
			.imageType = VK_IMAGE_TYPE_2D,
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.extent = { SIDE, SIDE, 1 },
			.mipLevels = 1,
			.arrayLayers = renders,
			.samples = VK_SAMPLE_COUNT_1_BIT,
			.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
		};
		VkMemoryRequirements req;
		VkImage img;

		MUST(vkCreateImage(d->d, &ici, NULL, &img));
		vkGetImageMemoryRequirements(d->d, img, &req);
		MUST(vkBindImageMemory(d->d, img,
				       mem_alloc(d, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0), 0));
		for (int i = 0; i < renders; i++) {
			const VkImageViewCreateInfo vci = {
				.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
				.image = img,
				.viewType = VK_IMAGE_VIEW_TYPE_2D,
				.format = ici.format,
				.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, i, 1 },
			};

			MUST(vkCreateImageView(d->d, &vci, NULL, &view[i]));
		}

		/* The host has waited for the round before, so nothing has to be waited for here. */
		const VkImageMemoryBarrier2 ib = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
			.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = img,
			.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, renders },
		};
		const VkDependencyInfo di = {
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount = 1,
			.pImageMemoryBarriers = &ib,
		};

		vkCmdPipelineBarrier2(job->c, &di);
		vkCmdBindDescriptorSets(job->c, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, 0, 1,
					&b->set, 0, NULL);
	}
	for (int i = 0; i < commands(s); i++) {
		const struct step st = step_of(s, i);
		const struct push p = {
			.src = src_region(j, st.src) * WORDS,
			.aux = (j * REGIONS + st.aux) * WORDS,
			.dst = (j * REGIONS + st.dst) * WORDS,
			.k = step_k(j, i),
			.reps = 1,
		};

		if (st.render) {
			const VkRenderingAttachmentInfo att = {
				.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
				.imageView = view[next++],
				.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
				.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
				.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
			};
			const VkRenderingInfo ri = {
				.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
				.renderArea = area,
				.layerCount = 1,
				.colorAttachmentCount = 1,
				.pColorAttachments = &att,
			};

			vkCmdBeginRendering(job->c, &ri);
			vkCmdBindPipeline(job->c, VK_PIPELINE_BIND_POINT_GRAPHICS, d->gfx);
			push(d, job->c, p);
			/*
			 * Four instances, each a quarter of the picture: Mesa may turn a single
			 * rectangle into a compute job, and this has to be a render.
			 */
			vkCmdDraw(job->c, 6, 4, 0, 0);
			vkCmdEndRendering(job->c);
		} else {
			vkCmdBindPipeline(job->c, VK_PIPELINE_BIND_POINT_COMPUTE, d->comp);
			push(d, job->c, p);
			vkCmdDispatch(job->c, WORDS / 64, 1, 1);
		}
		if (st.barrier && i + 1 < commands(s))
			barrier(job->c, both, both);
	}
	barrier(job->c, both, VK_PIPELINE_STAGE_2_HOST_BIT);
	MUST(vkEndCommandBuffer(job->c));
}

static void jobs_open(const struct dev *d, struct buf *b, struct job *jobs, int n)
{
	buf_make(d, b, sizeof(want) / 4);
	for (int j = 0; j < n; j++) {
		jobs[j] = (struct job){ .fd = -1 };
		jobs[j].c = cmd_make(d);
		jobs[j].tl = timeline_make(d, false);
		jobs[j].fence = fence_make(d);
		job_record(d, b, &jobs[j], j);
	}
}

/* Writes the inputs, spoils everything else, and works out what the GPU has to leave there. */
static void jobs_fill(const struct buf *b, uint32_t round, int n)
{
	uint32_t (*all)[WORDS] = (uint32_t (*)[WORDS])want;

	for (int j = 0; j < n; j++)
		for (int r = 0; r < REGIONS; r++)
			for (uint32_t i = 0; i < WORDS; i++)
				want[j][r][i] = r == R_IN  ? (i + 1) * 40503u + round * 65537 + j :
						r == R_AUX ? ((i + round) * 2654435761u) ^ j :
							     0xdead0000 + r;
	memcpy(b->p, want, n * sizeof(want[0]));
	for (int j = 0; j < n; j++)
		for (int i = 0; i < commands(&shapes[j]); i++) {
			const struct step st = step_of(&shapes[j], i);
			const uint32_t *src = all[src_region(j, st.src)], *aux = want[j][st.aux];
			uint32_t *dst = want[j][st.dst];

			for (int w = 0; w < WORDS; w++)
				dst[w] = src[w] * MUL + aux[w] + step_k(j, i);
		}
}

static VkResult job_send(const struct dev *d, struct job *job, int j, VkSemaphore wait, uint64_t wv,
			 uint64_t val)
{
	const VkFenceGetFdInfoKHR gi = {
		.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
		.fence = job->fence,
		.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
	};
	const VkResult r = submit(d, shapes[j].queue, job->c, wait, wv, job->tl, val, job->fence);

	job->sent = r == VK_SUCCESS;
	job->failed = !job->sent;
	if (!job->sent)
		return r;
	job->fd = -1;
	job->by_fence = !d->gpu->sync_fd || d->get_fence_fd(d->d, &gi, &job->fd) != VK_SUCCESS;
	return r;
}

/* 1: ended well, below 0: the errno the kernel ended it with, 0: still not ended. */
static int job_wait(const struct dev *d, struct job *job, int64_t until)
{
	struct sync_file_info info = { .status = 1 };
	struct pollfd p = { .fd = job->fd, .events = POLLIN };
	int r;

	if (job->by_fence) {
		const int64_t left = until - now_ms();
		const VkResult v = vkWaitForFences(d->d, 1, &job->fence, VK_TRUE,
						   (uint64_t)(left > 0 ? left : 0) * 1000000);

		if (v == VK_TIMEOUT)
			return 0;
		must(v, "vkWaitForFences");
		MUST(vkResetFences(d->d, 1, &job->fence));
		return 1;
	}
	if (job->fd < 0)
		return 1;
	do {
		const int64_t left = until - now_ms();

		r = poll(&p, 1, left > 0 ? (int)left : 0);
	} while (r < 0 && errno == EINTR);
	if (r <= 0)
		return 0;
	if (ioctl(job->fd, SYNC_IOC_FILE_INFO, &info))
		info.status = 1;	/* the numbers in memory still decide */
	close(job->fd);
	job->fd = -1;
	return info.status ? info.status : 1;
}

/* Waits for all jobs that were sent. Afterwards Vulkan knows too that they have ended. */
static bool jobs_wait(const struct dev *d, struct job *jobs, int n, uint64_t val, int *status)
{
	const int64_t until = now_ms() + WAIT_MS;
	VkSemaphore s[JOBS];
	uint64_t v[JOBS];
	uint32_t count = 0;
	int open = 0;

	for (int j = 0; j < n; j++) {
		status[j] = 0;
		if (!jobs[j].sent)
			continue;
		status[j] = job_wait(d, &jobs[j], until);
		open += !status[j];
		s[count] = jobs[j].tl;
		v[count++] = val;
	}
	if (!open && !wait_values(d, s, v, count, 5000))
		open = 1;
	sh->timeouts += open;
	return !open;
}

__attribute__((format(printf, 1, 2)))
static void first_bad(const char *fmt, ...)
{
	va_list ap;

	if (sh->first[0])
		return;
	va_start(ap, fmt);
	vsnprintf(sh->first, sizeof(sh->first), fmt, ap);
	va_end(ap);
}

static bool job_right(const struct buf *b, int j, int *region, int *word)
{
	const uint32_t *got = b->p + j * REGIONS * WORDS, *right = (const uint32_t *)want[j];

	if (!memcmp(got, want[j], sizeof(want[j])))
		return true;
	for (int i = 0; i < REGIONS * WORDS; i++)
		if (got[i] != right[i]) {
			*region = i / WORDS;
			*word = i % WORDS;
			break;
		}
	return false;
}

/* Sorts one ended submit into right, wrong, out of memory, ... */
static void job_count(const struct buf *b, struct job *jobs, int j, int status)
{
	const int from = shapes[j].from;
	int region = 0, word = 0;

	jobs[j].error = status == -ENOMEM;
	if (job_right(b, j, &region, &word)) {
		/* A queue may hand the error of a submit on to the next ones. */
		sh->correct++;
		sh->carried += status < 0;
		return;
	}
	jobs[j].failed = true;
	/*
	 * Its input was never written. Or the input is right but carries the ENOMEM of an earlier
	 * submit: then the kernel cancels this one. That earlier submit has been counted.
	 */
	if (from >= 0 && (jobs[from].failed ||
			  (jobs[from].error && (status == -ECANCELED || status == -ENOMEM)))) {
		sh->skipped++;
	} else if (status == -ENOMEM) {
		sh->enomem++;
	} else if (status < 0) {
		sh->other++;
		first_bad("round %d, submit %d (%d commands): the kernel ended it with errno %d",
			  sh->round, j, commands(&shapes[j]), -status);
	} else {
		const uint32_t *got = b->p + (j * REGIONS + region) * WORDS + word;

		sh->wrong++;
		first_bad("round %d, submit %d (%d commands), region %d, word %d: 0x%08x, not 0x%08x",
			  sh->round, j, commands(&shapes[j]), region, word, *got,
			  want[j][region][word]);
	}
}

/* ---- The child processes ---- */

static void probe_main(void *arg)
{
	struct gpu g;
	struct dev d;

	(void)arg;
	gpu_open(&g, true);
	dev_open(&d, &g);
}

static void part1_main(void *arg)
{
	static struct job jobs[JOBS];
	int status[JOBS];
	struct gpu g;
	struct hold a;
	struct dev b;
	struct buf mem;
	VkSemaphore in;
	uint64_t val = 0;

	(void)arg;
	gpu_open(&g, false);
	hold_open(&a, &g);
	dev_open(&b, &g);
	jobs_open(&b, &mem, jobs, JOBS);
	in = timeline_import(&b, timeline_export(&a));
	sh->hold_ms = a.us / 1000;
	sh->ready = 1;
	while (!sh->go)
		sleep_us(1000);
	while (sh->round < max_rounds && now_ms() < sh->part1_end) {
		VkResult r = VK_SUCCESS;
		int late = 0;

		sh->round++;
		sh->beat++;
		val++;
		jobs_fill(&mem, sh->round, JOBS);
		if (a.dirty)
			r = hold_record(&a);
		if (r == VK_SUCCESS)
			r = hold_submit(&a, 1);
		if (r == VK_ERROR_OUT_OF_HOST_MEMORY) {
			sh->hold_refused++;
			sleep_us(10000);
			continue;
		}
		must(r, "submit of the long job");
		for (int j = 0; j < JOBS; j++) {
			const int from = shapes[j].from;

			if (from >= 0 && !jobs[from].sent) {
				jobs[j].sent = false;
				jobs[j].failed = true;
				sh->skipped++;
				continue;
			}
			r = job_send(&b, &jobs[j], j, from < 0 ? in : jobs[from].tl,
				     from < 0 ? a.val : val, val);
			if (r == VK_ERROR_OUT_OF_HOST_MEMORY) {
				sh->enomem++;
				continue;
			}
			must(r, "vkQueueSubmit2 of a dependent submit");
			sh->submits++;
			if (!hold_runs(&a))
				late++;
			else if (from < 0)
				sh->kept_wait++;
			else
				sh->kept_input++;
		}
		if (!wait_values(&a.d, &a.tl, &a.val, 1, WAIT_MS)) {
			sh->timeouts++;
			give_up(END_TIMEOUT, "round %d: the long job does not end", sh->round);
		}
		if (!hold_right(&a, 1)) {
			sh->wrong++;
			first_bad("round %d: the long job has a wrong result", sh->round);
		}
		if (!jobs_wait(&b, jobs, JOBS, val, status))
			give_up(END_TIMEOUT, "round %d: submits did not end within %d s", sh->round,
				WAIT_MS / 1000);
		for (int j = 0; j < JOBS; j++)
			if (jobs[j].sent)
				job_count(&mem, jobs, j, status[j]);
		if (late && a.reps < a.most) {	/* too short for this machine */
			a.reps += a.reps / 4;
			a.dirty = true;
		}
	}
}

/* Part 2: a small job in a new process, to see that the GPU still works. */
static void check_main(void *arg)
{
	static struct job jobs[JOBS];
	int status[JOBS], region, word;
	struct gpu g;
	struct dev d;
	struct buf mem;

	(void)arg;
	gpu_open(&g, false);
	dev_open(&d, &g);
	jobs_open(&d, &mem, jobs, CHECK_JOBS);
	jobs_fill(&mem, 1, CHECK_JOBS);
	for (int j = 0; j < CHECK_JOBS; j++)
		must(job_send(&d, &jobs[j], j, VK_NULL_HANDLE, 0, 1), "vkQueueSubmit2 of a check");
	if (!jobs_wait(&d, jobs, CHECK_JOBS, 1, status))
		give_up(END_TIMEOUT, "a new process: its submits did not end");
	for (int j = 0; j < CHECK_JOBS; j++)
		if (status[j] < 0 || !job_right(&mem, j, &region, &word))
			give_up(END_WRONG, "a new process: submit %d is wrong (status %d)", j, status[j]);
}

/* Part 2: runs the long jobs that the processes to be ended wait for. */
static void holder_main(void *arg)
{
	const int sock = *(int *)arg;
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u = { { 0 } };
	char byte = 0;
	struct iovec io = { &byte, 1 };
	struct msghdr msg = {
		.msg_iov = &io, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	uint64_t seen = 0;
	struct gpu g;
	struct hold a;
	int fd;

	gpu_open(&g, false);
	hold_open(&a, &g);
	fd = timeline_export(&a);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &fd, sizeof(int));
	if (sendmsg(sock, &msg, 0) != 1)
		give_up(END_SETUP, "cannot pass the semaphore on: %s", strerror(errno));
	for (;;) {
		const uint64_t req = sh->req;
		int64_t until, began, ended;
		int n;

		if (req == seen) {
			sleep_us(300);
			continue;
		}
		seen = req;
		n = hold_count(&a, sh->req_ms);
		began = now_us();
		must(hold_submit(&a, n), "submit of the long jobs");
		sh->hold_val = a.val;
		sh->hold_seq = req;
		until = now_ms() + WAIT_MS;
		while (hold_runs(&a)) {
			if (now_ms() > until)
				give_up(END_TIMEOUT, "part 2: the long jobs do not end");
			sleep_us(500);
		}
		ended = now_us();
		sh->hold_end = ended;
		sh->hold_done = a.val;
		if ((ended - began) / n < a.us)	/* the GPU got faster: take more jobs next time */
			a.us = (ended - began) / n + 1;
		if (!wait_values(&a.d, &a.tl, &a.val, 1, WAIT_MS))
			give_up(END_TIMEOUT, "part 2: the long jobs do not end");
		if (!hold_right(&a, n))
			sh->hold_wrong++;
		sh->hold_idle = req;
	}
}

enum how { BY_EXIT, BY_ATEXIT, BY_KILL };
struct victim { int ms; bool own_hold; enum how how; int fd; uint64_t req; };

/* Part 2: a process that ends, or is killed, while its submits are kept. */
static void victim_main(void *arg)
{
	const struct victim *v = arg;
	static struct job jobs[JOBS];
	struct gpu g;
	struct hold a;
	struct dev b;
	struct buf mem;
	VkSemaphore in;
	uint64_t val;
	int kept = 0;

	gpu_open(&g, false);
	if (v->own_hold)
		hold_open(&a, &g);
	dev_open(&b, &g);
	jobs_open(&b, &mem, jobs, JOBS);
	jobs_fill(&mem, 1, JOBS);
	in = timeline_import(&b, v->own_hold ? timeline_export(&a) : dup(v->fd));
	if (v->own_hold) {
		must(hold_submit(&a, hold_count(&a, v->ms)), "submit of the long jobs");
		val = a.val;
	} else {
		sh->req_ms = v->ms;
		sh->req = v->req;
		for (int64_t t = now_ms(); sh->hold_seq != v->req; sleep_us(200))
			if (now_ms() - t > WAIT_MS)
				give_up(END_TIMEOUT, "part 2: no long job was started");
		val = sh->hold_val;
	}
	for (int j = 0; j < JOBS; j++) {
		const int from = shapes[j].from;

		must(job_send(&b, &jobs[j], j, from < 0 ? in : jobs[from].tl, from < 0 ? val : 1, 1),
		     "vkQueueSubmit2 of a dependent submit");
		kept += !reached(&b, in, val);
	}
	sh->v_end = now_us();
	sh->v_kept = reached(&b, in, val) ? 0 : kept;
	sh->v_state = 1;
	if (v->how == BY_EXIT)
		_exit(END_OK);
	if (v->how == BY_ATEXIT)
		exit(END_OK);
	for (;;)
		pause();
}

/* ---- The main process: starts the others, never touches Vulkan, so it cannot hang there ---- */

static bool failed;		/* something is wrong */
static bool untested;		/* nothing is wrong so far, but the test could not do its work */
static pid_t live[64];

__attribute__((format(printf, 1, 2)))
static void fail(const char *fmt, ...)
{
	va_list ap;

	failed = true;
	printf("why     ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

__attribute__((format(printf, 1, 2)))
static void no_result(const char *fmt, ...)
{
	va_list ap;

	untested = true;
	printf("why     ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

static void on_signal(int sig)
{
	(void)sig;
	stopped = 1;
}

static pid_t spawn(void (*fn)(void *), void *arg)
{
	pid_t pid;

	fflush(NULL);
	pid = fork();
	if (!pid) {
		/* The main process ends its children, also after Ctrl-C and when it is killed. */
		signal(SIGINT, SIG_IGN);
		signal(SIGQUIT, SIG_IGN);
		signal(SIGTERM, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != main_pid)
			_exit(END_SETUP);
		fn(arg);
		_exit(END_OK);
	}
	if (pid < 0) {
		fail("fork failed: %s", strerror(errno));
		return -1;
	}
	for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++)
		if (!live[i]) {
			live[i] = pid;
			break;
		}
	return pid;
}

/* True when `pid` has ended, waiting up to `ms`. */
static bool reap(pid_t pid, int64_t ms, int *status)
{
	const int64_t until = now_ms() + ms;

	for (;;) {
		const pid_t r = waitpid(pid, status, WNOHANG);

		if (r == pid || (r < 0 && errno == ECHILD)) {
			for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++)
				if (live[i] == pid)
					live[i] = 0;
			return true;
		}
		if (now_ms() >= until)
			return false;
		sleep_us(1000);
	}
}

static void end_child(pid_t pid)
{
	int status;

	if (pid <= 0)
		return;
	kill(pid, SIGKILL);
	if (!reap(pid, WAIT_MS, &status))
		fail("process %d does not end after SIGKILL", (int)pid);
}

static void end_all(void)
{
	for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++)
		if (live[i])
			kill(live[i], SIGKILL);
	for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++)
		if (live[i])
			end_child(live[i]);
}

/* ---- Memory pressure ---- */

static struct {
	bool on;
	int n, killed;
	pid_t pid[MAX_PRESS];
	long long reserve, start, swap, low_free, low_avail, scan, stall;	/* KiB, counts */
} press;

/* Sums the lines of a /proc file that start with `key`. */
static long long proc_sum(const char *path, const char *key)
{
	static char text[65536];
	const size_t len = strlen(key);
	long long sum = 0;
	size_t have = 0;
	ssize_t r;
	const int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return 0;
	while (have < sizeof(text) - 1 && (r = read(fd, text + have, sizeof(text) - 1 - have)) > 0)
		have += r;
	close(fd);
	text[have] = 0;
	for (char *p = text; p; p = strchr(p, '\n')) {
		p += *p == '\n';
		if (!strncmp(p, key, len)) {
			p += len;
			while (*p && !isspace((unsigned char)*p))
				p++;
			sum += atoll(p);
		}
		if (!*p)
			break;
	}
	return sum;
}

static long long meminfo(const char *key) { return proc_sum("/proc/meminfo", key); }

/* Percent of the last ten seconds in which some process waited for memory. */
static int waited_for_memory(void)
{
	char text[128] = "", *p;
	const int fd = open("/proc/pressure/memory", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return 0;
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	close(fd);
	p = strstr(text, "avg10=");
	return p ? atoi(p + 6) : 0;
}

/*
 * Fills memory until only the reserve is available, with numbers that do not compress. Then it
 * writes to more pages than are left and gives each back with MADV_FREE. The kernel can take such a
 * page at any time, so it has to reclaim all the time but never has to kill for memory.
 */
static void press_main(void *arg)
{
	const int me = (int)(intptr_t)arg;
	const size_t page = sysconf(_SC_PAGESIZE), chunk = 16 << 20, piece = 4 << 20;
	const long long share = (press.start - press.reserve + press.swap / 2) / press.n;
	const size_t max = share / (chunk >> 10) + 1;
	const size_t area = ((size_t)press.reserve * 2048 / press.n / piece + 1) * piece;
	const int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
	uint64_t **chunks = calloc(max, sizeof(*chunks)), x = 88172645463325252ull + me;
	size_t n = 0, at = 0;
	char *churn;

	/* If memory runs out all the same, the kernel shall take this process and no other. */
	if (fd < 0 || write(fd, "1000", 4) != 4)
		_exit(END_SETUP);
	close(fd);
	churn = mmap(NULL, area, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
		     -1, 0);
	if (!chunks || churn == MAP_FAILED)
		_exit(END_SETUP);
	madvise(churn, area, MADV_NOHUGEPAGE);
	for (;;) {
		const long long avail = meminfo("MemAvailable:");

		if (avail < press.reserve / 4 * 3 && n) {
			munmap(chunks[--n], chunk);
			continue;
		}
		if (avail > press.reserve && n < max && meminfo("SwapFree:") >= press.swap / 2) {
			uint64_t *c = mmap(NULL, chunk, PROT_READ | PROT_WRITE,
					   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

			if (c != MAP_FAILED) {
				for (size_t i = 0; i < chunk / 8; i++) {
					x ^= x << 13;
					x ^= x >> 7;
					x ^= x << 17;
					c[i] = x;
				}
				chunks[n++] = c;
				if (avail > press.reserve + press.reserve / 4)
					continue;
			}
		}
		sh->full[me] = 1;
		for (int i = 0; i < 16; i++) {
			for (size_t o = 0; o < piece; o += page)
				churn[at + o] = 1;
			madvise(churn + at, piece, MADV_FREE);
			at = (at + piece) % area;
		}
		/* Leave the desktop room to breathe; systemd-oomd acts at 50 or 60 percent. */
		if (waited_for_memory() > 40)
			sleep_us(100000);
	}
}

static bool press_start(void)
{
	const long long total = meminfo("MemTotal:"), gib = 1 << 20;
	const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	const int fd = open("/proc/sys/vm/overcommit_memory", O_RDONLY | O_CLOEXEC);
	char mode = '0';
	int64_t until;
	bool full;

	if (fd >= 0) {
		if (read(fd, &mode, 1) != 1)
			mode = '0';
		close(fd);
	}
	if (mode == '2') {	/* no program could allocate any more, reserve or not */
		no_result("--pressure cannot run with vm.overcommit_memory=2");
		return false;
	}
	press.reserve = total / 10 < gib ? gib : total / 10 > 4 * gib ? 4 * gib : total / 10;
	press.start = meminfo("MemAvailable:");
	press.swap = meminfo("SwapFree:");
	press.n = cpus / 2 < 1 ? 1 : cpus / 2 > MAX_PRESS ? MAX_PRESS : (int)(cpus / 2);
	if (press.start < press.reserve + gib / 2) {
		no_result("only %lld MiB of memory are available: close some programs first",
			  press.start >> 10);
		return false;
	}
	press.low_free = press.low_avail = press.start;
	press.on = true;
	for (int i = 0; i < press.n; i++) {
		press.pid[i] = spawn(press_main, (void *)(intptr_t)i);
		if (press.pid[i] < 0)
			return false;
	}
	until = now_ms() + STALL_MS;
	do {
		sleep_us(50000);
		full = true;
		for (int i = 0; i < press.n; i++)
			full &= sh->full[i] != 0;
	} while (!full && !stopped && now_ms() < until);
	press.scan = proc_sum("/proc/vmstat", "pgscan_kswapd") + proc_sum("/proc/vmstat", "pgscan_direct");
	press.stall = proc_sum("/proc/vmstat", "allocstall");
	return true;
}

/* Called all the time while part 1 runs. */
static void press_look(void)
{
	static int64_t last;
	long long f, a;
	int status;

	if (!press.on || now_ms() - last < 50)
		return;
	last = now_ms();
	f = meminfo("MemFree:");
	a = meminfo("MemAvailable:");
	press.low_free = f < press.low_free ? f : press.low_free;
	press.low_avail = a < press.low_avail ? a : press.low_avail;
	for (int i = 0; i < press.n; i++) {
		if (press.pid[i] <= 0)
			continue;
		if (a < press.reserve / 3) {	/* somebody else needs much memory: step back */
			end_child(press.pid[i]);
			press.pid[i] = 0;
			press.killed++;
			break;
		}
		if (reap(press.pid[i], 0, &status)) {
			press.pid[i] = 0;
			press.killed++;
		}
	}
}

static void press_stop(void)
{
	long long scan, stall;

	if (!press.on)
		return;
	scan = proc_sum("/proc/vmstat", "pgscan_kswapd") + proc_sum("/proc/vmstat", "pgscan_direct") -
	       press.scan;
	stall = proc_sum("/proc/vmstat", "allocstall") - press.stall;
	for (int i = 0; i < press.n; i++)
		end_child(press.pid[i]);
	press.on = false;
	printf("memory  under pressure: lowest available %lld MiB, lowest free %lld MiB, "
	       "%lld pages scanned, %lld direct reclaims\n",
	       press.low_avail >> 10, press.low_free >> 10, scan, stall);
	if (press.killed)
		printf("note    %d of %d memory processes ended early\n", press.killed, press.n);
	if (!scan)
		no_result("--pressure made the kernel reclaim nothing");
}

/* ---- The parts ---- */

/*
 * Waits until `pid` has ended and returns its exit code. -1: it hung and was killed, -2: Ctrl-C,
 * -3: a signal ended it.
 */
static int watch(pid_t pid)
{
	unsigned beat = sh->beat;
	int64_t since = now_ms();
	int status = 0;

	if (pid < 0)
		return -3;
	while (!reap(pid, 0, &status)) {
		if (stopped) {
			end_child(pid);
			return -2;
		}
		press_look();
		if (sh->beat != beat) {
			beat = sh->beat;
			since = now_ms();
		}
		if (now_ms() - since > STALL_MS) {
			end_child(pid);
			return -1;
		}
		sleep_us(2000);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -3;
}

/* Waits until `flag` is set. False: `pid` ended first (*status), or it took too long (-1). */
static bool await_flag(_Atomic int *flag, pid_t pid, int *status)
{
	const int64_t until = now_ms() + STALL_MS;

	*status = -1;
	while (!*flag) {
		if (stopped || pid < 0 || now_ms() > until)
			return false;
		if (reap(pid, 0, status))
			return *flag;
		sleep_us(200);
	}
	return true;
}

static void explain(const char *who, int code)
{
	if (code == -1)
		fail("%s made no progress for %d s and was ended", who, STALL_MS / 1000);
	else if (code == -3)
		fail("%s was ended by a signal", who);
	else if (code > 0)
		fail("%s: %s", who, sh->why[0] ? sh->why : "it gave up");
}

static void run_part1(bool pressure, unsigned old_enomem)
{
	int code, status, restarts = 0;
	unsigned kept;

	for (;;) {
		pid_t pid;

		sh->ready = 0;
		pid = spawn(part1_main, NULL);
		if (!await_flag(&sh->ready, pid, &status)) {
			code = status == -1 ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) : -3;
			end_child(status == -1 ? pid : 0);
			break;
		}
		if (pressure && !press.on && !press_start()) {
			end_child(pid);
			return;
		}
		if (!sh->part1_end)
			sh->part1_end = now_ms() + PART1_MS;
		sh->go = 1;
		code = watch(pid);
		if (code != END_LOST || ++restarts > MAX_RESTARTS || sh->round >= max_rounds)
			break;
	}
	press_stop();

	kept = sh->kept_wait + sh->kept_input;
	printf("part 1  %d rounds, long job %u ms, %u submits, kept %u (%u for the long job, %u for a kept "
	       "submit): right %u, wrong %u, ENOMEM %u, device lost %u, other errors %u, timeouts %u\n",
	       sh->round, sh->hold_ms, sh->submits, kept, sh->kept_wait, sh->kept_input, sh->correct,
	       sh->wrong, sh->enomem, sh->lost, sh->other, sh->timeouts);
	if (sh->hold_refused)
		printf("note    %u rounds left out, ENOMEM for the long job\n", sh->hold_refused);
	if (sh->skipped)
		printf("note    %u submits not judged, their input failed before\n", sh->skipped);
	if (sh->carried)
		printf("note    %u right submits carry the error of another one\n", sh->carried);
	if (sh->first[0])
		printf("note    %s\n", sh->first);
	if (strstr(sh->chip, "M5 Ultra"))
		printf("note    on M5 Ultra both kinds of kept submits take the same way through the kernel\n");
	if (stopped)
		return;
	if (sh->round < max_rounds)
		printf("note    only %d of %d rounds: compare counts per submit, not in total\n", sh->round,
		       max_rounds);
	if (code != END_LOST || restarts > MAX_RESTARTS)
		explain("part 1", code);
	if (sh->wrong || sh->other || sh->timeouts || sh->lost)
		fail("part 1 has wrong results, errors, timeouts or a lost device");
	if (sh->enomem > old_enomem)
		fail("ENOMEM %u times. Run the same on the old kernel and give its count N with "
		     "--old-enomem N. The count varies from run to run", sh->enomem);
	if (!sh->kept_wait || !sh->kept_input)
		no_result("nothing could be kept");
	else if (kept < sh->submits / 2)
		no_result("fewer than half of the submits were kept");
	if (!sh->correct)
		fail("part 1 has no right result");
}

static bool await_holder(pid_t holder, uint64_t req)
{
	const int64_t until = now_ms() + STALL_MS;
	int status;

	while (sh->hold_idle != req) {
		if (stopped || now_ms() > until)
			return false;
		if (reap(holder, 0, &status))
			return false;
		sleep_us(200);
	}
	return true;
}

static int recv_fd(int sock)
{
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	char byte;
	struct iovec io = { &byte, 1 };
	struct msghdr msg = {
		.msg_iov = &io, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct pollfd p = { .fd = sock, .events = POLLIN };
	struct cmsghdr *cm;
	int fd = -1;

	for (int64_t t = now_ms(); poll(&p, 1, 200) <= 0;)
		if (stopped || now_ms() - t > STALL_MS)
			return -1;
	if (recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) <= 0)
		return -1;
	cm = CMSG_FIRSTHDR(&msg);
	if (cm && cm->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(cm), sizeof(int));
	return fd;
}

static void run_part2(void)
{
	/*
	 * The kernel may wait up to one second for the kept submits of a process that ends, then it cancels
	 * them. The first Mac did not wait, neither after an exit nor after SIGKILL. So the output has the
	 * number of processes that waited, but the result does not depend on it.
	 */
	static const struct victim plan[] = {
		{ .ms = 150, .how = BY_EXIT }, { .ms = 150, .how = BY_KILL },
		{ .ms = 150, .how = BY_ATEXIT }, { .ms = 150, .how = BY_EXIT, .own_hold = true },
		{ .ms = 150, .how = BY_KILL, .own_hold = true }, { .ms = 1600, .how = BY_EXIT },
		{ .ms = 150, .how = BY_EXIT }, { .ms = 150, .how = BY_KILL },
		{ .ms = 150, .how = BY_ATEXIT }, { .ms = 150, .how = BY_EXIT, .own_hold = true },
		{ .ms = 150, .how = BY_KILL, .own_hold = true }, { .ms = 1600, .how = BY_KILL },
		{ .ms = 150, .how = BY_KILL }, { .ms = 150, .how = BY_KILL, .own_hold = true },
		{ .ms = 1600, .how = BY_EXIT },
	};
	enum { N = sizeof(plan) / sizeof(plan[0]) };
	int sock[2], fd, status, ended = 0, by_kill = 0, while_kept = 0, works = 0;
	int cancels = 0, waited = 0;
	int64_t longest = 0;
	uint64_t req = 0;
	pid_t holder;

	sh->why[0] = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sock)) {
		fail("socketpair: %s", strerror(errno));
		return;
	}
	holder = spawn(holder_main, &sock[1]);
	close(sock[1]);
	fd = holder < 0 ? -1 : recv_fd(sock[0]);
	close(sock[0]);
	if (fd < 0 && !stopped)
		fail("part 2 could not start: %s", sh->why);
	for (int i = 0; i < N && fd >= 0 && !stopped; i++) {
		struct victim v = plan[i];
		int64_t died, gone;
		bool kept;
		pid_t pid;
		int code;

		v.fd = fd;
		if (!v.own_hold)
			v.req = ++req;
		sh->v_state = 0;
		sh->v_kept = 0;
		pid = spawn(victim_main, &v);
		if (!await_flag(&sh->v_state, pid, &status)) {
			if (status == -1)
				end_child(pid);
			if (!stopped)
				explain("a process of part 2", status == -1 ? -1 :
					WIFEXITED(status) ? WEXITSTATUS(status) : -3);
			break;
		}
		kept = sh->v_kept > 0;
		died = sh->v_end;
		if (v.how == BY_KILL) {
			died = now_us();
			kill(pid, SIGKILL);
			if (!v.own_hold)
				kept &= sh->hold_done < sh->hold_val;
		}
		if (!reap(pid, WAIT_MS, &status)) {
			fail("a process with kept submits did not end within %d s", WAIT_MS / 1000);
			break;
		}
		gone = now_us();
		died = gone - died;
		longest = died > longest ? died : longest;
		ended++;
		by_kill += v.how == BY_KILL;
		while_kept += kept;

		code = watch(spawn(check_main, NULL));
		if (code) {
			explain("the GPU does not work after a process ended", code);
			break;
		}
		works++;
		if (!v.own_hold && !await_holder(holder, req)) {
			if (!stopped)
				fail("part 2: the process with the long jobs: %s",
				     sh->why[0] ? sh->why : "no answer");
			break;
		}
		/*
		 * The process and its queues were gone, and the job its submits waited for still ran. So the
		 * kernel cannot have published them, it has cancelled them. The 50 ms are for a late look.
		 */
		if (!v.own_hold && kept && sh->hold_end - gone > 50000) {
			cancels++;
			waited += v.how != BY_KILL && died >= 900000;
		}
	}
	end_child(holder);
	printf("part 2  %d of %d processes ended (%d by SIGKILL), %d while submits were kept, %d had them "
	       "cancelled (%d after the kernel's wait of 1 s), the longest took %lld ms; GPU right "
	       "afterwards %d of %d\n",
	       ended, N, by_kill, while_kept, cancels, waited, (long long)(longest / 1000), works, N);
	if (stopped)
		return;
	if (sh->hold_wrong)
		fail("part 2: %u long jobs of a process that went on are wrong", sh->hold_wrong);
	if (ended < N || works < N)
		fail("part 2 is not complete");
	else if (while_kept < N * 3 / 4)
		no_result("too few processes ended while their submits were kept");
}

static void usage(void)
{
	puts("kept-submits [--pressure] [--rounds N] [--old-enomem N] [--any-driver]\n"
	     "  --pressure      part 1 with nearly all memory in use (a reserve stays free)\n"
	     "  --rounds N      rounds of part 1, 200 without this option\n"
	     "  --old-enomem N  allow N times ENOMEM, the count of the same run on the old kernel\n"
	     "  --any-driver    also run without drm/aurora, always ends with NO RESULT\n"
	     "Close other programs that use the GPU first. Exit code: 0 pass, 1 FAIL, 3 NO RESULT");
}

static bool number(const char *s, int *out)
{
	char *end;
	const long v = s ? strtol(s, &end, 10) : -1;

	if (v < 0 || v > 1000000 || *end || end == s)
		return false;
	*out = (int)v;
	return true;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	bool pressure = false;
	int old_enomem = 0, code;
	struct utsname u;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--pressure")) {
			pressure = true;
		} else if (!strcmp(argv[i], "--any-driver")) {
			any_driver = true;
		} else if (!strcmp(argv[i], "--rounds") && number(argv[i + 1], &max_rounds) &&
			   max_rounds) {
			i++;
		} else if (!strcmp(argv[i], "--old-enomem") && number(argv[i + 1], &old_enomem)) {
			i++;
		} else {
			usage();
			return strcmp(argv[i], "--help") ? 2 : 0;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	main_pid = getpid();
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGQUIT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	code = watch(spawn(probe_main, NULL));
	uname(&u);
	printf("test    kept-submits version %s%s\n", VERSION, pressure ? ", --pressure" : "");
	printf("chip    %s\n", sh->chip[0] ? sh->chip : "unknown");
	printf("driver  %s, kernel driver %s\n", sh->driver[0] ? sh->driver : "unknown",
	       sh->drm[0] ? sh->drm : "unknown");
	printf("kernel  %s %s\n", u.release, u.version);
	printf("memory  %lld MiB, %lld MiB available\n", meminfo("MemTotal:") >> 10,
	       meminfo("MemAvailable:") >> 10);
	if (code == END_SETUP)
		no_result("this machine: %s", sh->why);
	else if (code)
		explain("this machine", code);
	else if (!any_driver && (!strncmp(sh->chip, "Apple M1 ", 9) || !strncmp(sh->chip, "Apple M2 ", 9)))
		no_result("M1 and M2 use other code in the kernel, this test says nothing about them");
	else if (!any_driver && sh->queues < 2)
		no_result("Vulkan offers one queue only, this test needs two");
	if (!failed && !untested && !stopped)
		run_part1(pressure, old_enomem);
	if (!failed && !untested && !stopped)
		run_part2();
	end_all();
	if (stopped)
		no_result("stopped by a signal");
	if (any_driver)
		no_result("--any-driver was given");
	puts(failed ? "FAIL" : untested ? "NO RESULT" : "pass");
	return failed ? 1 : untested ? 3 : 0;
}
