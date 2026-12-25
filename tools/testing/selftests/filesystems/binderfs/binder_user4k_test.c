// SPDX-License-Identifier: GPL-2.0
/*
 * Send a buffer that spans several kernel pages between two processes that use
 * 4K pages on a kernel with larger ones. The receive buffer has the size that
 * Android's libbinder asks for, which is no multiple of the kernel's page size,
 * and starts in the middle of a kernel page.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/types.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>

#include "kselftest.h"

#ifndef PR_AURORA_SET_EXEC_PAGE_SIZE
#define PR_AURORA_SET_EXEC_PAGE_SIZE 0x41555001
#endif

#define MNT "/tmp/binder_user4k"
#define DEV MNT "/user4k"
#define DATA_SIZE 100000
#define USER_PAGE 4096
#define MAP_ADDR ((void *)(0x500000000000UL + USER_PAGE))

static unsigned char data[DATA_SIZE];

static int open_binder(void)
{
	int fd = open(DEV, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		ksft_exit_fail_msg("open: %s\n", strerror(errno));
	if (mmap(MAP_ADDR, (1 << 20) - 2 * USER_PAGE, PROT_READ,
		 MAP_PRIVATE | MAP_NORESERVE | MAP_FIXED_NOREPLACE, fd, 0) == MAP_FAILED)
		ksft_exit_fail_msg("mmap: %s\n", strerror(errno));
	return fd;
}

/* Write one command, then read until @want arrives. */
static void talk(int fd, uint32_t cmd, struct binder_transaction_data *td, uint32_t want)
{
	struct {
		uint32_t cmd;
		struct binder_transaction_data td;
	} __attribute__((packed)) out = { .cmd = cmd };
	char in[256];
	struct binder_write_read bwr = {
		.write_size = sizeof(cmd),
		.write_buffer = (uintptr_t)&out,
		.read_size = sizeof(in),
		.read_buffer = (uintptr_t)in,
	};

	if (_IOC_SIZE(cmd)) {
		out.td = *td;
		bwr.write_size = sizeof(out);
	}
	for (;;) {
		size_t pos = 0;

		bwr.read_consumed = 0;
		if (ioctl(fd, BINDER_WRITE_READ, &bwr))
			ksft_exit_fail_msg("BINDER_WRITE_READ: %s\n", strerror(errno));
		bwr.write_size = 0;
		bwr.write_consumed = 0;
		while (pos < bwr.read_consumed) {
			uint32_t br;

			memcpy(&br, in + pos, sizeof(br));
			pos += sizeof(br);
			if (br == want) {
				memcpy(td, in + pos, sizeof(*td));
				return;
			}
			if (br == BR_DEAD_REPLY || br == BR_FAILED_REPLY)
				ksft_exit_fail_msg("transaction failed: %#x\n", br);
			pos += _IOC_SIZE(br);
		}
	}
}

static int intact(const struct binder_transaction_data *td)
{
	return td->data_size == DATA_SIZE &&
	       !memcmp((void *)(uintptr_t)td->data.ptr.buffer, data, DATA_SIZE);
}

static void fill_td(struct binder_transaction_data *td)
{
	memset(td, 0, sizeof(*td));
	td->data_size = DATA_SIZE;
	td->data.ptr.buffer = (uintptr_t)data;
}

int main(int argc, char **argv)
{
	struct binderfs_device device = { .name = "user4k" };
	struct binder_transaction_data td;
	int fd, ctl, status;
	uint32_t zero = 0;
	pid_t pid;

	if (argc == 1) {
		ksft_print_header();
		if (sysconf(_SC_PAGESIZE) == USER_PAGE)
			ksft_exit_skip("the kernel already uses 4K pages\n");
		if (prctl(PR_AURORA_SET_EXEC_PAGE_SIZE, USER_PAGE, 0, 0, 0))
			ksft_exit_skip("no 4K processes on this kernel\n");
		execl("/proc/self/exe", argv[0], "4k", NULL);
		ksft_exit_fail_msg("exec: %s\n", strerror(errno));
	}

	ksft_set_plan(2);
	if (sysconf(_SC_PAGESIZE) != USER_PAGE)
		ksft_exit_fail_msg("page size is %ld\n", sysconf(_SC_PAGESIZE));
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		ksft_exit_skip("needs root\n");
	mkdir(MNT, 0700);
	if (mount(NULL, MNT, "binder", 0, NULL))
		ksft_exit_skip("no binderfs: %s\n", strerror(errno));
	ctl = open(MNT "/binder-control", O_RDONLY | O_CLOEXEC);
	if (ctl < 0 || ioctl(ctl, BINDER_CTL_ADD, &device))
		ksft_exit_fail_msg("add device: %s\n", strerror(errno));

	for (int i = 0; i < DATA_SIZE; i++)
		data[i] = i * 131 + (i >> 8) * 7;

	fd = open_binder();
	if (ioctl(fd, BINDER_SET_CONTEXT_MGR, &zero))
		ksft_exit_fail_msg("context manager: %s\n", strerror(errno));

	pid = fork();
	if (!pid) {
		close(fd);
		fd = open_binder();
		fill_td(&td);
		talk(fd, BC_TRANSACTION, &td, BR_REPLY);
		_exit(!intact(&td));
	}

	talk(fd, BC_ENTER_LOOPER, &td, BR_TRANSACTION);
	ksft_test_result(intact(&td), "transaction\n");
	fill_td(&td);
	talk(fd, BC_REPLY, &td, BR_TRANSACTION_COMPLETE);
	waitpid(pid, &status, 0);
	ksft_test_result(!status, "reply\n");
	ksft_finished();
}
