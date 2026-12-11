// SPDX-License-Identifier: GPL-2.0-only
/*
 * pcie-ep-notify-test: endpoint side test tool for pcie-ep-notify.
 *
 * Runs on the endpoint and exercises /dev/pcie-ep-notifyN:
 *
 *   pcie-ep-notify-test [-d DEVICE] poll [TIMEOUT_MS]
 *       Wait with poll() until the host kicks the channel, then check that
 *       poll() keeps reporting the kick until it is read, read() it, and
 *       check that poll() then reports nothing. Exit status 0 means that all
 *       of this held, 2 that no kick came in time and 1 that a check failed.
 *   pcie-ep-notify-test [-d DEVICE] nonblock
 *       Check that a read() with O_NONBLOCK fails with EAGAIN when no kick
 *       has arrived since the file was opened.
 *   pcie-ep-notify-test [-d DEVICE] notify
 *       write() to the device, which raises the MSI of the channel to the
 *       host. Prints the error, e.g. ENOTCONN when the host has not enabled
 *       the vector.
 *
 * The default device is /dev/pcie-ep-notify0. The host kicks a channel by
 * incrementing host_kick in the table in BAR0, e.g. with pcie-ep-host.
 *
 * Copyright 2026 IBM Corp.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_DEV	"/dev/pcie-ep-notify0"

/* Returns the revents of one poll() for POLLIN, or -1 on error */
static int poll_in(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int ret = poll(&pfd, 1, timeout_ms);

	if (ret < 0) {
		perror("poll");
		return -1;
	}

	return ret ? pfd.revents : 0;
}

static int check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok  " : "FAIL", what);

	return !ok;
}

static int cmd_poll(const char *dev, int timeout_ms)
{
	uint32_t count;
	int fd, rev, bad = 0;

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	printf("waiting up to %d ms for a kick of the host\n", timeout_ms);
	rev = poll_in(fd, timeout_ms);
	if (rev < 0)
		return 1;
	if (!rev) {
		fprintf(stderr, "timeout: no kick\n");
		return 2;
	}
	bad += check(rev & POLLIN, "poll() reports POLLIN for the kick");

	rev = poll_in(fd, 0);
	bad += check(rev > 0 && (rev & POLLIN),
		     "poll() still reports it before it is read");

	if (read(fd, &count, sizeof(count)) != sizeof(count)) {
		perror("read");
		return 1;
	}
	printf("read() returned host_kick count %u\n", count);
	bad += check(count != 0, "the count is not zero");

	rev = poll_in(fd, 0);
	bad += check(rev == 0, "poll() reports nothing after the read");

	close(fd);
	printf("%s\n", bad ? "FAILED" : "PASSED");

	return bad ? 1 : 0;
}

static int cmd_nonblock(const char *dev)
{
	uint32_t count;
	ssize_t n;
	int fd, bad;

	fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	n = read(fd, &count, sizeof(count));
	bad = check(n < 0 && errno == EAGAIN,
		    "read() with O_NONBLOCK fails with EAGAIN with no kick");
	if (n >= 0)
		printf("read() returned %zd bytes, count %u: a kick had arrived\n",
		       n, count);
	else if (errno != EAGAIN)
		printf("read() failed: %s\n", strerror(errno));

	close(fd);

	return bad;
}

static int cmd_notify(const char *dev)
{
	int fd, ret = 0;

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	if (write(fd, "x", 1) != 1) {
		printf("write() failed: %s\n", strerror(errno));
		ret = 1;
	} else {
		printf("write() raised the interrupt\n");
	}

	close(fd);

	return ret;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-d DEVICE] poll [TIMEOUT_MS]\n"
		"       %s [-d DEVICE] nonblock\n"
		"       %s [-d DEVICE] notify\n",
		prog, prog, prog);
}

int main(int argc, char **argv)
{
	const char *prog = argv[0];
	const char *dev = DEFAULT_DEV;
	const char *cmd;
	int opt;

	while ((opt = getopt(argc, argv, "d:h")) != -1) {
		if (opt != 'd') {
			usage(prog);
			return opt == 'h' ? 0 : 1;
		}
		dev = optarg;
	}
	if (optind >= argc) {
		usage(prog);
		return 1;
	}
	cmd = argv[optind];
	argc -= optind;
	argv += optind;

	if (!strcmp(cmd, "poll") && (argc == 1 || argc == 2)) {
		long timeout_ms = 10000;
		char *end;

		if (argc == 2) {
			errno = 0;
			timeout_ms = strtol(argv[1], &end, 0);
			if (errno || end == argv[1] || *end || timeout_ms < 0 ||
			    timeout_ms > INT_MAX) {
				fprintf(stderr, "bad timeout: %s\n", argv[1]);
				return 1;
			}
		}
		return cmd_poll(dev, timeout_ms);
	} else if (!strcmp(cmd, "nonblock") && argc == 1) {
		return cmd_nonblock(dev);
	} else if (!strcmp(cmd, "notify") && argc == 1) {
		return cmd_notify(dev);
	}

	usage(prog);

	return 1;
}
