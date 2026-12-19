/*
 * bl-probe.c - diagnostic for the backlight of the Fysetc 5" DSI panel.
 *
 * Talks to the panel MCU (I2C 0x45) directly, next to the kernel driver, to
 * find out how this unit can be dimmed. Not installed by the package.
 *
 * Build:  gcc -O2 -Wall -o bl-probe bl-probe.c
 * Run as root:
 *   bl-probe scan                read every register once
 *   bl-probe sweep [MS]          write every value to REG_PWM (0x86), MS apart
 *                                (default 150): first with the backlight on,
 *                                then starting from off
 *   bl-probe set REG VAL         write one register
 *   bl-probe pwm HZ PERCENT [S]  switch the backlight on/off at HZ (decimals
 *                                allowed) with PERCENT on-time for S seconds
 *                                (default 10)
 * Options before the command: -b /dev/i2c-2   -a 0x45
 *
 * Every command leaves the backlight on (REG_PWM = 0xff), also after Ctrl-C.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#define REG_PWM 0x86

static int fd, addr = 0x45;
static volatile sig_atomic_t stop;

static void on_signal(int sig) { (void)sig; stop = 1; }

/* I2C_RDWR also works while the kernel driver is bound to the address. */
static int wr(uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	struct i2c_msg m = { .addr = addr, .len = 2, .buf = buf };
	struct i2c_rdwr_ioctl_data x = { .msgs = &m, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &x) < 0 ? -errno : 0;
}

static int wr_retry(uint8_t reg, uint8_t val)
{
	int ret = 0;
	for (int i = 0; i < 10; i++) {
		ret = wr(reg, val);
		if (!ret) break;
		usleep(2000);
	}
	return ret;
}

static int rd(uint8_t reg, uint8_t *val)
{
	struct i2c_msg m[2] = {
		{ .addr = addr, .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	struct i2c_rdwr_ioctl_data x = { .msgs = m, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &x) < 0 ? -errno : 0;
}

static long long now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void sleep_until(long long ns)
{
	struct timespec t = { ns / 1000000000LL, ns % 1000000000LL };
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR && !stop)
		;
}

static int cmd_scan(void)
{
	printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\n");
	for (int r = 0; r < 256; r++) {
		uint8_t v;
		if (r % 16 == 0) printf("%02x: ", r);
		if (rd(r, &v) == 0) printf("%02x ", v);
		else printf("-- ");
		if (r % 16 == 15) putchar('\n');
		usleep(3000);
	}
	return 0;
}

static void sweep_pass(int from, int to, int step, int ms)
{
	for (int v = from; v != to && !stop; v += step) {
		int ret = wr_retry(REG_PWM, v);
		printf("\r0x86 = 0x%02x%s", v, ret ? "  (write failed)\n" : "");
		fflush(stdout);
		usleep(ms * 1000);
	}
	putchar('\n');
}

static int cmd_sweep(int ms)
{
	printf("Pass 1: backlight on, values 0xfe down to 0x01. Watch for any change.\n");
	wr_retry(REG_PWM, 0xff);
	sleep(1);
	sweep_pass(0xfe, 0x00, -1, ms);
	if (stop) return 0;
	printf("Pass 2: backlight off, values 0x01 up to 0xfe. Watch for any light.\n");
	wr_retry(REG_PWM, 0xff);
	sleep(1);
	wr_retry(REG_PWM, 0x00);
	sleep(1);
	sweep_pass(0x01, 0xff, 1, ms);
	return 0;
}

static int cmd_pwm(double hz, int pct, int secs)
{
	long long period = (long long)(1e9 / hz), on = period * pct / 100;
	long long t = now_ns() + 10000000, end = t + secs * 1000000000LL;
	long long late_max = 0, dur_max = 0, dur_sum = 0;
	long n = 0, failed = 0;
	struct sched_param sp = { .sched_priority = 50 };

	if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
		fprintf(stderr, "no realtime priority (%s): timing will be worse\n", strerror(errno));
	mlockall(MCL_CURRENT | MCL_FUTURE);
	printf("%.2f Hz (period %lld us), %d %% on, %d s ...\n", hz, period / 1000, pct, secs);

	while (t < end && !stop) {
		for (int edge = 0; edge < 2; edge++) {
			long long due = t + (edge ? on : 0), a, b;
			sleep_until(due);
			a = now_ns();
			if (wr(REG_PWM, edge ? 0x00 : 0xff)) failed++;
			b = now_ns();
			if (a - due > late_max) late_max = a - due;
			if (b - a > dur_max) dur_max = b - a;
			dur_sum += b - a;
			n++;
		}
		t += period;
	}
	sp.sched_priority = 0;
	sched_setscheduler(0, SCHED_OTHER, &sp);
	printf("writes: %ld, failed: %ld, write time avg %lld us max %lld us, latest start %lld us\n",
	       n, failed, n ? dur_sum / n / 1000 : 0, dur_max / 1000, late_max / 1000);
	return 0;
}

int main(int argc, char **argv)
{
	const char *bus = "/dev/i2c-2";
	struct sigaction sa = { .sa_handler = on_signal };
	int opt, rc = 2;

	while ((opt = getopt(argc, argv, "+b:a:")) != -1) {
		if (opt == 'b') bus = optarg;
		else if (opt == 'a') addr = strtol(optarg, NULL, 0);
		else goto usage;
	}
	argc -= optind; argv += optind;
	if (argc < 1) goto usage;

	fd = open(bus, O_RDWR);
	if (fd < 0) { perror(bus); return 1; }
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (!strcmp(argv[0], "scan") && argc == 1) {
		return cmd_scan();
	} else if (!strcmp(argv[0], "sweep") && argc <= 2) {
		int ms = argc == 2 ? atoi(argv[1]) : 150;
		if (ms < 10 || ms > 5000) goto usage;
		rc = cmd_sweep(ms);
	} else if (!strcmp(argv[0], "set") && argc == 3) {
		int reg = strtol(argv[1], NULL, 0), val = strtol(argv[2], NULL, 0);
		if (reg < 0 || reg > 255 || val < 0 || val > 255) goto usage;
		rc = wr_retry(reg, val);
		printf("0x%02x = 0x%02x: %s\n", reg, val, rc ? strerror(-rc) : "ok");
		return rc ? 1 : 0;
	} else if (!strcmp(argv[0], "pwm") && (argc == 3 || argc == 4)) {
		double hz = atof(argv[1]);
		int pct = atoi(argv[2]), secs = argc == 4 ? atoi(argv[3]) : 10;
		if (hz < 20 || hz > 1000 || pct < 1 || pct > 99 || secs < 1 || secs > 600) goto usage;
		rc = cmd_pwm(hz, pct, secs);
	} else {
		goto usage;
	}
	if (wr_retry(REG_PWM, 0xff))
		fprintf(stderr, "could not switch the backlight back on\n");
	close(fd);
	return rc;

usage:
	fprintf(stderr,
		"usage: bl-probe [-b /dev/i2c-2] [-a 0x45] scan\n"
		"       bl-probe ... sweep [MS]            MS 10..5000, default 150\n"
		"       bl-probe ... set REG VAL\n"
		"       bl-probe ... pwm HZ PERCENT [S]    HZ 20..1000, PERCENT 1..99\n");
	return 2;
}
