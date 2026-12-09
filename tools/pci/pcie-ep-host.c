// SPDX-License-Identifier: GPL-2.0-only
/*
 * pcie-ep-host: host side test tool for pci-epf-pcie-device.
 *
 * Maps BAR0 of the endpoint through sysfs, so it needs no driver on the host
 * but must run as root. It reads the channel table at the start of BAR0
 * (include/uapi/linux/pci-epf-pcie-device.h) and does what a host driver
 * would do:
 *
 *   pcie-ep-host [-d DOMAIN:BUS:DEV.FN] info
 *       Print the channel table.
 *   pcie-ep-host [-d ...] kick CHANNEL
 *       Increment host_kick of the channel: tells the endpoint that the data
 *       that the host put in the shared memory is there.
 *   pcie-ep-host [-d ...] ring CHANNEL
 *       Increment host_kick of the channel and write db_data to db_bar at
 *       db_offset to ring the MSI doorbell.
 *   pcie-ep-host [-d ...] wait CHANNEL [TIMEOUT_MS]
 *       Wait until bmc_kick of the channel changes: the endpoint has kicked
 *       the host. The MSI that goes with it needs a host driver; the counter
 *       does not.
 *   pcie-ep-host [-d ...] read OFFSET LENGTH
 *   pcie-ep-host [-d ...] write OFFSET TEXT
 *       Access the shared memory, OFFSET is counted from the end of the
 *       table (data_off).
 *
 * Without -d the first device with vendor 0x1957 and device 0x0808 is used.
 *
 * Copyright 2026 IBM Corp.
 */

#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/pci-epf-pcie-device.h>

#ifndef PCI_SYSFS
#define PCI_SYSFS	"/sys/bus/pci/devices"
#endif
#define EP_VENDOR	0x1957
#define EP_DEVICE	0x0808

struct bar {
	uint8_t		*base;
	size_t		size;
	uint32_t	nchan;
	uint32_t	entry_size;
	uint32_t	data_off;
	uint32_t	db_bar;
	uint32_t	db_offset;
	uint32_t	db_data;
};

/* BAR0 is device memory: every access must really happen, once, as written */
static uint32_t rd32(const struct bar *b, size_t off)
{
	return le32toh(__atomic_load_n((uint32_t *)(b->base + off),
				       __ATOMIC_RELAXED));
}

static uint16_t rd16(const struct bar *b, size_t off)
{
	return le16toh(__atomic_load_n((uint16_t *)(b->base + off),
				       __ATOMIC_RELAXED));
}

static uint8_t rd8(const struct bar *b, size_t off)
{
	return __atomic_load_n(b->base + off, __ATOMIC_RELAXED);
}

static void wr32(const struct bar *b, size_t off, uint32_t val)
{
	__atomic_store_n((uint32_t *)(b->base + off), htole32(val),
			 __ATOMIC_RELAXED);
}

static void wr8(const struct bar *b, size_t off, uint8_t val)
{
	__atomic_store_n(b->base + off, val, __ATOMIC_RELAXED);
}

static size_t chan_off(const struct bar *b, unsigned int ch, size_t field)
{
	return offsetof(struct pcie_ep_table, chan) + ch * b->entry_size +
	       field;
}

static int read_id(const char *dev, const char *name, unsigned long *id)
{
	char path[PATH_MAX];
	char buf[32];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), PCI_SYSFS "/%s/%s", dev, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	*id = strtoul(buf, NULL, 0);

	return 0;
}

/* Find the first device with the endpoint's IDs, copy its address to @dev */
static int find_device(char *dev, size_t len)
{
	struct dirent *de;
	DIR *d = opendir(PCI_SYSFS);
	int ret = -1;

	if (!d) {
		perror(PCI_SYSFS);
		return -1;
	}

	while ((de = readdir(d))) {
		unsigned long vendor, device;

		if (de->d_name[0] == '.')
			continue;
		if (read_id(de->d_name, "vendor", &vendor) ||
		    read_id(de->d_name, "device", &device))
			continue;
		if (vendor == EP_VENDOR && device == EP_DEVICE) {
			snprintf(dev, len, "%s", de->d_name);
			ret = 0;
			break;
		}
	}
	closedir(d);

	if (ret)
		fprintf(stderr, "no device %04x:%04x found, use -d\n",
			EP_VENDOR, EP_DEVICE);

	return ret;
}

/* Map BAR0 and check the table */
static int bar_open(struct bar *b, const char *dev)
{
	char path[PATH_MAX];
	struct stat st;
	int fd;

	snprintf(path, sizeof(path), PCI_SYSFS "/%s/resource0", dev);
	fd = open(path, O_RDWR | O_SYNC);
	if (fd < 0 || fstat(fd, &st)) {
		perror(path);
		return -1;
	}

	b->size = st.st_size;
	if (b->size < PCIE_EP_TABLE_SIZE) {
		fprintf(stderr, "%s: BAR0 is too small (%zu bytes)\n", path,
			b->size);
		close(fd);
		return -1;
	}

	b->base = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (b->base == MAP_FAILED) {
		perror("mmap");
		return -1;
	}

	if (rd32(b, offsetof(struct pcie_ep_table, magic)) != PCIE_EP_TABLE_MAGIC) {
		fprintf(stderr, "%s: no channel table: the endpoint is not up\n",
			dev);
		return -1;
	}

	b->nchan = rd16(b, offsetof(struct pcie_ep_table, nchan));
	b->entry_size = rd32(b, offsetof(struct pcie_ep_table, entry_size));
	b->data_off = rd32(b, offsetof(struct pcie_ep_table, data_off));
	b->db_bar = rd32(b, offsetof(struct pcie_ep_table, db_bar));
	b->db_offset = rd32(b, offsetof(struct pcie_ep_table, db_offset));
	b->db_data = rd32(b, offsetof(struct pcie_ep_table, db_data));

	if (rd16(b, offsetof(struct pcie_ep_table, version)) !=
	    PCIE_EP_TABLE_VERSION) {
		fprintf(stderr, "%s: unknown table version\n", dev);
		return -1;
	}
	if (b->entry_size < sizeof(struct pcie_ep_table_chan) ||
	    offsetof(struct pcie_ep_table, chan) +
	    (size_t)b->nchan * b->entry_size > PCIE_EP_TABLE_SIZE ||
	    b->data_off > b->size) {
		fprintf(stderr, "%s: the channel table is not valid\n", dev);
		return -1;
	}

	return 0;
}

static int parse_num(const char *s, unsigned long max, unsigned long *val)
{
	char *end;

	errno = 0;
	*val = strtoul(s, &end, 0);
	if (errno || end == s || *end || *val > max) {
		fprintf(stderr, "bad number: %s\n", s);
		return -1;
	}

	return 0;
}

static int parse_chan(const struct bar *b, const char *s, unsigned int *ch)
{
	unsigned long val;

	if (parse_num(s, UINT_MAX, &val))
		return -1;
	if (val >= b->nchan) {
		fprintf(stderr, "channel %lu: the table has %u channels\n",
			val, b->nchan);
		return -1;
	}
	*ch = val;

	return 0;
}

/* The range must be in the shared memory; *off becomes the offset in BAR0 */
static int parse_range(const struct bar *b, const char *offs, size_t len,
		       size_t *off)
{
	unsigned long val;

	if (parse_num(offs, ULONG_MAX, &val))
		return -1;
	if (val > b->size - b->data_off ||
	    len > b->size - b->data_off - val) {
		fprintf(stderr, "offset 0x%lx length %zu: the shared memory has %zu bytes\n",
			val, len, b->size - b->data_off);
		return -1;
	}
	*off = b->data_off + val;

	return 0;
}

static uint32_t chan_rd(const struct bar *b, unsigned int ch, size_t field)
{
	return rd32(b, chan_off(b, ch, field));
}

static int cmd_info(const struct bar *b)
{
	unsigned int ch;

	printf("BAR0 size %zu, %u channels, entry size %u, shared memory at 0x%x (%zu bytes)\n",
	       b->size, b->nchan, b->entry_size, b->data_off,
	       b->size - b->data_off);
	if (b->db_bar != PCIE_EP_NO_BAR)
		printf("doorbell on BAR%u at offset 0x%x, data 0x%08x\n",
		       b->db_bar, b->db_offset, b->db_data);
	else
		printf("doorbell: none (polling fallback)\n");

	for (ch = 0; ch < b->nchan; ch++) {
		uint32_t flags = chan_rd(b, ch, offsetof(struct pcie_ep_table_chan, flags));
		uint32_t vec = chan_rd(b, ch, offsetof(struct pcie_ep_table_chan, msi_vector));
		uint32_t bmc = chan_rd(b, ch, offsetof(struct pcie_ep_table_chan, bmc_kick));
		uint32_t host = chan_rd(b, ch, offsetof(struct pcie_ep_table_chan, host_kick));

		printf("channel %u: %s, msi vector %u, bmc_kick %u, host_kick %u\n",
		       ch, flags & PCIE_EP_CHAN_F_ENABLED ? "enabled" : "unused",
		       vec, bmc, host);
	}

	return 0;
}

static int cmd_kick(const struct bar *b, const char *chs)
{
	unsigned int ch;
	size_t off;

	if (parse_chan(b, chs, &ch))
		return 1;

	off = chan_off(b, ch, offsetof(struct pcie_ep_table_chan, host_kick));
	/* The data must be there before the counter changes */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	wr32(b, off, rd32(b, off) + 1);
	printf("channel %u: host_kick is now %u\n", ch, rd32(b, off));

	return 0;
}

static int cmd_ring(const struct bar *b, const char *dev, const char *chs)
{
	char path[PATH_MAX];
	struct stat st;
	uint8_t *db_base;
	unsigned int ch;
	size_t off;
	int fd;

	if (parse_chan(b, chs, &ch))
		return 1;

	off = chan_off(b, ch, offsetof(struct pcie_ep_table_chan, host_kick));
	/* The data must be there before the counter changes */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	wr32(b, off, rd32(b, off) + 1);

	if (b->db_bar == PCIE_EP_NO_BAR) {
		printf("channel %u: host_kick is now %u (no doorbell configured)\n",
		       ch, rd32(b, off));
		return 0;
	}

	snprintf(path, sizeof(path), PCI_SYSFS "/%s/resource%u", dev, b->db_bar);
	fd = open(path, O_RDWR | O_SYNC);
	if (fd < 0 || fstat(fd, &st)) {
		perror(path);
		return 1;
	}

	if ((size_t)st.st_size < b->db_offset + sizeof(uint32_t)) {
		fprintf(stderr, "%s: BAR%u is too small for offset 0x%x\n",
			path, b->db_bar, b->db_offset);
		close(fd);
		return 1;
	}

	db_base = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (db_base == MAP_FAILED) {
		perror("mmap doorbell BAR");
		return 1;
	}

	/* Write doorbell data to ring the MSI doorbell */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	__atomic_store_n((uint32_t *)(db_base + b->db_offset), htole32(b->db_data),
			 __ATOMIC_RELAXED);
	munmap(db_base, st.st_size);

	printf("channel %u: host_kick is now %u, rung doorbell on BAR%u (offset 0x%x, data 0x%08x)\n",
	       ch, rd32(b, off), b->db_bar, b->db_offset, b->db_data);

	return 0;
}

static int cmd_wait(const struct bar *b, const char *chs, const char *tmo)
{
	struct timespec ts = { .tv_nsec = 1000000 };	/* 1 ms */
	unsigned long timeout_ms = 0;
	unsigned long waited = 0;
	unsigned int ch;
	uint32_t first, now;
	size_t off;

	if (parse_chan(b, chs, &ch) ||
	    (tmo && parse_num(tmo, UINT_MAX, &timeout_ms)))
		return 1;

	off = chan_off(b, ch, offsetof(struct pcie_ep_table_chan, bmc_kick));
	first = rd32(b, off);
	printf("channel %u: bmc_kick is %u, waiting for a change\n", ch, first);

	for (;;) {
		now = rd32(b, off);
		if (now != first)
			break;
		if (tmo && waited >= timeout_ms) {
			fprintf(stderr, "timeout\n");
			return 2;
		}
		nanosleep(&ts, NULL);
		waited++;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	printf("channel %u: bmc_kick changed to %u after %lu ms\n", ch, now,
	       waited);

	return 0;
}

static int cmd_read(const struct bar *b, const char *offs, const char *lens)
{
	unsigned long len;
	size_t off, i;

	if (parse_num(lens, UINT_MAX, &len) || parse_range(b, offs, len, &off))
		return 1;

	for (i = 0; i < len; i++) {
		if (i % 16 == 0)
			printf("%s%08zx:", i ? "\n" : "", i + off - b->data_off);
		printf(" %02x", rd8(b, off + i));
	}
	printf("\n");

	return 0;
}

static int cmd_write(const struct bar *b, const char *offs, const char *text)
{
	size_t len = strlen(text) + 1;	/* with the terminating zero */
	size_t off, i;

	if (parse_range(b, offs, len, &off))
		return 1;

	for (i = 0; i < len; i++)
		wr8(b, off + i, text[i]);
	printf("wrote %zu bytes\n", len);

	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-d DOMAIN:BUS:DEV.FN] COMMAND\n"
		"  info\n"
		"  kick CHANNEL\n"
		"  ring CHANNEL\n"
		"  wait CHANNEL [TIMEOUT_MS]\n"
		"  read OFFSET LENGTH\n"
		"  write OFFSET TEXT\n",
		prog);
}

int main(int argc, char **argv)
{
	char found[NAME_MAX + 1];
	const char *dev = NULL;
	const char *prog = argv[0];
	const char *cmd;
	struct bar b;
	int opt, ret;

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

	if (!dev) {
		if (find_device(found, sizeof(found)))
			return 1;
		dev = found;
	}
	if (bar_open(&b, dev))
		return 1;

	if (!strcmp(cmd, "info") && argc == 1) {
		ret = cmd_info(&b);
	} else if (!strcmp(cmd, "kick") && argc == 2) {
		ret = cmd_kick(&b, argv[1]);
	} else if (!strcmp(cmd, "ring") && argc == 2) {
		ret = cmd_ring(&b, dev, argv[1]);
	} else if (!strcmp(cmd, "wait") && (argc == 2 || argc == 3)) {
		ret = cmd_wait(&b, argv[1], argc == 3 ? argv[2] : NULL);
	} else if (!strcmp(cmd, "read") && argc == 3) {
		ret = cmd_read(&b, argv[1], argv[2]);
	} else if (!strcmp(cmd, "write") && argc == 3) {
		ret = cmd_write(&b, argv[1], argv[2]);
	} else {
		usage(prog);
		ret = 1;
	}

	munmap(b.base, b.size);

	return ret;
}
