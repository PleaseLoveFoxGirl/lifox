// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <unistd.h>

#define PAYLOAD 4040U
#define MARKER "LIFOX_PLAINTEXT_MARKER_7f3c9d2b8a64e510"
static char mode[64] = "basic";
static int failures;

static void finish(int status)
{
	sync();
	if (!status)
		printf("LIFOX_TEST_%s_PASS\n", mode);
	else
		printf("LIFOX_TEST_%s_FAIL\n", mode);
	fflush(NULL);
	reboot(RB_POWER_OFF);
	sleep(2);
	_exit(status);
}

static void check(int condition, const char *fmt, ...)
{
	va_list ap;

	if (condition)
		return;
	failures++;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, " (errno=%d %s)\n", errno, strerror(errno));
	finish(1);
}

static void write_all(int fd, const void *buffer, size_t len)
{
	const uint8_t *p = buffer;
	size_t done = 0;

	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);
		check(n > 0 || (n < 0 && errno == EINTR), "write failed at %zu", done);
		if (n > 0)
			done += (size_t)n;
	}
}

static void pread_all(int fd, void *buffer, size_t len, off_t offset)
{
	uint8_t *p = buffer;
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done, offset + (off_t)done);
		check(n > 0 || (n < 0 && errno == EINTR), "pread failed at %zu", done);
		if (n > 0)
			done += (size_t)n;
	}
}

static void fill_anchor(uint8_t buf[PAYLOAD])
{
	size_t i;

	for (i = 0; i < PAYLOAD; i++)
		buf[i] = (uint8_t)(i * 37U + 11U);
	memcpy(buf, MARKER, sizeof(MARKER));
}

static void create_anchor(void)
{
	uint8_t buf[PAYLOAD];
	int fd;

	fill_anchor(buf);
	fd = open("/mnt/anchor", O_CREAT | O_EXCL | O_RDWR, 0644);
	check(fd >= 0, "create anchor");
	write_all(fd, buf, sizeof(buf));
	check(!fsync(fd), "fsync anchor");
	check(!close(fd), "close anchor");
}

static void verify_anchor(void)
{
	uint8_t expected[PAYLOAD], actual[PAYLOAD];
	int fd = open("/mnt/anchor", O_RDONLY);

	check(fd >= 0, "open anchor");
	fill_anchor(expected);
	pread_all(fd, actual, sizeof(actual), 0);
	check(!memcmp(expected, actual, sizeof(actual)), "anchor data mismatch");
	check(!close(fd), "close verified anchor");
}

static void verify_sequential(void)
{
	const size_t len = 130 * 2 * PAYLOAD + 123;
	uint8_t *buf = malloc(32768), *expected = malloc(32768);
	size_t done = 0;
	int fd;

	check(buf && expected, "allocate sequential buffers");
	fd = open("/mnt/seq", O_RDONLY);
	check(fd >= 0, "open persistent sequential file");
	while (done < len) {
		size_t take = len - done < 32768 ? len - done : 32768;
		size_t i;

		for (i = 0; i < take; i++)
			expected[i] = (uint8_t)((done + i) * 13U + ((done + i) >> 8));
		pread_all(fd, buf, take, (off_t)done);
		check(!memcmp(buf, expected, take), "sequential mismatch at %zu", done);
		done += take;
	}
	check(lseek(fd, 0, SEEK_END) == (off_t)len, "sequential size mismatch");
	close(fd);
	free(buf);
	free(expected);
}

static void basic_test(void)
{
	const size_t seq_len = 130 * 2 * PAYLOAD + 123;
	uint8_t *buf = malloc(32768);
	uint8_t *verify = malloc(PAYLOAD * 3);
	struct stat st;
	struct statfs before, after;
	uint64_t free_before;
	int fd, i;
	const int sparse_count = 180;

	check(buf && verify, "allocate test buffers");
	check(!mount("/dev/vda", "/mnt", "lifoxfs", 0, ""), "mount lifoxfs");
	check(!mkdir("/mnt/a", 0755) || errno == EEXIST, "mkdir a");
	check(!mkdir("/mnt/a/b", 0755) || errno == EEXIST, "mkdir a/b");
	create_anchor();

	fd = open("/mnt/seq", O_CREAT | O_EXCL | O_RDWR, 0644);
	check(fd >= 0, "create sequential");
	{
		size_t done = 0;

		while (done < seq_len) {
			size_t take = seq_len - done < 32768 ? seq_len - done : 32768;
			size_t j;

			for (j = 0; j < take; j++)
				buf[j] = (uint8_t)((done + j) * 13U + ((done + j) >> 8));
			write_all(fd, buf, take);
			done += take;
		}
	}
	check(!fsync(fd) && !close(fd), "sync sequential");
	verify_sequential();
	sync();
	check(!statfs("/mnt", &before), "statfs before temporary files");
	free_before = before.f_ffree;

	/* A full nonzero tail must be zero after shrink followed by extension. */
	for (i = 0; i < 3 * (int)PAYLOAD; i++)
		verify[i] = 0xa5;
	fd = open("/mnt/a/b/tail", O_CREAT | O_EXCL | O_RDWR, 0644);
	check(fd >= 0, "create tail file");
	write_all(fd, verify, 3 * PAYLOAD);
	check(!ftruncate(fd, 2 * PAYLOAD + 13), "shrink tail file");
	check(!ftruncate(fd, 3 * PAYLOAD), "extend tail file");
	memset(verify, 0xff, 3 * PAYLOAD);
	pread_all(fd, verify, 3 * PAYLOAD, 0);
	for (i = 0; i < 13; i++)
		check(verify[2 * PAYLOAD + i] == 0xa5, "preserved tail prefix changed");
	for (i = 2 * PAYLOAD + 13; i < 3 * (int)PAYLOAD; i++)
		check(verify[i] == 0, "truncated tail exposed old data at %d", i);
	check(!fsync(fd) && !close(fd) && !unlink("/mnt/a/b/tail"), "unlink tail file");

	/* 180 separated extents exceed both inline capacity and one chain block. */
	fd = open("/mnt/a/b/sparse", O_CREAT | O_EXCL | O_RDWR, 0644);
	check(fd >= 0, "create sparse extent file");
	for (i = 0; i < sparse_count; i++) {
		uint8_t value = (uint8_t)(i + 1);
		off_t off = (off_t)i * 2 * PAYLOAD;

		check(pwrite(fd, &value, 1, off) == 1, "sparse pwrite %d", i);
	}
	check(!fsync(fd), "fsync sparse");
	for (i = 0; i < sparse_count; i++) {
		uint8_t value = 0;

		check(pread(fd, &value, 1, (off_t)i * 2 * PAYLOAD) == 1 && value == (uint8_t)(i + 1),
		      "sparse verify %d", i);
	}
	check(!ftruncate(fd, 40 * PAYLOAD + 13), "truncate sparse chain");
	check(!ftruncate(fd, (off_t)(sparse_count - 1) * 2 * PAYLOAD + 1), "extend sparse chain");
	for (i = 0; i < sparse_count; i++) {
		uint8_t value = 0xff;
		off_t off = (off_t)i * 2 * PAYLOAD;

		check(pread(fd, &value, 1, off) == 1, "sparse post-truncate read %d", i);
		if (i <= 20)
			check(value == (uint8_t)(i + 1), "sparse retained extent %d", i);
		else
			check(value == 0, "sparse removed extent %d returned data", i);
	}
	check(!fsync(fd) && !close(fd) && !unlink("/mnt/a/b/sparse"), "unlink sparse chain");

	for (i = 0; i < 30; i++) {
		char path[128];

		snprintf(path, sizeof(path), "/mnt/a/b/temp-%02d", i);
		fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
		check(fd >= 0, "create directory fanout %d", i);
		write_all(fd, &i, sizeof(i));
		check(!close(fd), "close fanout %d", i);
	}
	for (i = 0; i < 30; i++) {
		char path[128];

		snprintf(path, sizeof(path), "/mnt/a/b/temp-%02d", i);
		check(!unlink(path), "unlink fanout %d", i);
	}

	fd = open("/mnt/a/b/file", O_CREAT | O_EXCL | O_RDWR, 0644);
	check(fd >= 0, "create rename source");
	write_all(fd, "rename-data", 11);
	check(!fsync(fd) && !close(fd), "sync rename source");
	check(!rename("/mnt/a/b/file", "/mnt/a/b/file2"), "same-directory rename");
	check(!rename("/mnt/a/b/file2", "/mnt/a/file2"), "cross-directory rename");
	check(!rename("/mnt/a/b", "/mnt/b2"), "cross-parent directory rename");
	check(!stat("/mnt/b2", &st) && st.st_nlink == 2, "moved directory nlink");
	check(!stat("/mnt", &st) && st.st_nlink == 4, "root nlink after directory move");
	check(!stat("/mnt/a", &st) && st.st_nlink == 2, "old parent nlink after move");
	check(rename("/mnt/b2", "/mnt/a") < 0 &&
	      (errno == EEXIST || errno == ENOTEMPTY), "rename over nonempty target rejected");
	fd = open("/mnt/b2/keep", O_CREAT | O_EXCL | O_WRONLY, 0600);
	check(fd >= 0, "create nonempty-directory witness");
	check(!close(fd), "close nonempty-directory witness");
	check(rmdir("/mnt/b2") < 0 && errno == ENOTEMPTY, "rmdir nonempty rejected");
	check(!unlink("/mnt/b2/keep"), "unlink nonempty-directory witness");
	check(!umount("/mnt"), "first umount");
	check(!mount("/dev/vda", "/mnt", "lifoxfs", 0, ""), "remount lifoxfs");
	verify_anchor();
	verify_sequential();
	fd = open("/mnt/a/file2", O_RDONLY);
	check(fd >= 0, "persistent renamed file");
	pread_all(fd, buf, 11, 0);
	check(!memcmp(buf, "rename-data", 11), "renamed file data");
	close(fd);
	check(!statfs("/mnt", &after), "statfs after remount");
	check(after.f_ffree + 1 == free_before, "inode free count did not recover: %llu + 1 != %llu",
	      (unsigned long long)after.f_ffree, (unsigned long long)free_before);
	check(!umount("/mnt"), "final umount");
	finish(0);
}

static void expected_mount_failure(void)
{
	int rc = mount("/dev/vda", "/mnt", "lifoxfs", 0, "");

	check(rc < 0, "invalid volume/password mounted successfully");
	if (!strcmp(mode, "oldv1"))
		check(errno == EOPNOTSUPP, "v1 sealed rejection was not EOPNOTSUPP");
	else if (!strcmp(mode, "wrong"))
		check(errno == EACCES, "wrong password rejection was not EACCES");
	else
		check(errno == EINVAL, "invalid geometry rejection was not EINVAL");
	finish(0);
}

static void tamper_test(void)
{
	uint8_t buf[16];
	int fd;

	check(!mount("/dev/vda", "/mnt", "lifoxfs", 0, ""), "mount tampered sealed volume");
	fd = open("/mnt/anchor", O_RDONLY);
	check(fd >= 0, "open anchor on tampered volume");
	check(pread(fd, buf, sizeof(buf), 0) < 0 && (errno == EBADMSG || errno == EIO),
	      "tampered ciphertext did not fail authentication");
	close(fd);
	check(!umount("/mnt"), "umount tampered volume");
	finish(0);
}

static void rewrite_test(void)
{
	uint8_t buf[PAYLOAD];
	int fd;

	check(!mount("/dev/vda", "/mnt", "lifoxfs", 0, ""), "mount rewrite volume");
	fd = open("/mnt/anchor", O_RDWR);
	check(fd >= 0, "open rewrite anchor");
	fill_anchor(buf);
	check(pwrite(fd, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf), "rewrite anchor");
	check(!fsync(fd) && !close(fd) && !umount("/mnt"), "sync rewrite anchor");
	finish(0);
}

static void read_mode(void)
{
	char cmd[4096];
	int fd = open("/proc/cmdline", O_RDONLY);
	ssize_t n;
	char *p;

	check(fd >= 0, "open cmdline");
	n = read(fd, cmd, sizeof(cmd) - 1);
	check(n > 0, "read cmdline");
	cmd[n] = 0;
	close(fd);
	p = strstr(cmd, "lifox.test=");
	if (p) {
		char *end;
		p += strlen("lifox.test=");
		end = strchr(p, ' ');
		if (!end)
			end = p + strlen(p);
		if ((size_t)(end - p) < sizeof(mode)) {
			memcpy(mode, p, (size_t)(end - p));
			mode[end - p] = 0;
		}
	}
}

int main(void)
{
	int tries;

	for (tries = 0; tries < 3; tries++) {
		int fd = open("/dev/console", O_RDWR);
		if (fd >= 0) {
			dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
			if (fd > 2)
				close(fd);
			break;
		}
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/mnt", 0755);
	check(!mount("proc", "/proc", "proc", 0, "") || errno == EBUSY, "mount proc");
	check(!mount("sysfs", "/sys", "sysfs", 0, "") || errno == EBUSY, "mount sysfs");
	check(!mount("devtmpfs", "/dev", "devtmpfs", 0, "") || errno == EBUSY, "mount devtmpfs");
	for (tries = 0; tries < 100 && access("/dev/vda", F_OK); tries++)
		usleep(50000);
	check(!access("/dev/vda", F_OK), "wait for /dev/vda");
	read_mode();
	printf("LIFOX_TEST_BEGIN %s\n", mode);
	if (!strcmp(mode, "basic"))
		basic_test();
	else if (!strcmp(mode, "rewrite"))
		rewrite_test();
	else if (!strcmp(mode, "tamper"))
		tamper_test();
	else if (!strcmp(mode, "wrong") || !strcmp(mode, "oldv1") ||
		 !strcmp(mode, "truncated") || !strcmp(mode, "corrupt"))
		expected_mount_failure();
	else
		check(0, "unknown test mode %s", mode);
	return 0;
}
