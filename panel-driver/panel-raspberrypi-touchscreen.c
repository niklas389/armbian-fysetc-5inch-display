/*
 * Copyright © 2016-2017 Broadcom
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * Portions of this file (derived from panel-simple.c) are:
 *
 * Copyright (C) 2013, NVIDIA Corporation.  All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/*
 * Raspberry Pi 7" touchscreen panel driver.
 *
 * The 7" touchscreen consists of a DPI LCD panel, a Toshiba
 * TC358762XBG DSI-DPI bridge, and an I2C-connected Atmel ATTINY88-MUR
 * controlling power management, the LCD PWM, and initial register
 * setup of the Tohsiba.
 *
 * This driver controls the TC358762 and ATTINY88, presenting a DSI
 * device with a drm_panel.
 *
 * Modified for the Fysetc 5" clone on BTT Pi2/CB2: panel timing, burst video
 * mode, and a backlight device with software dimming. The clone's MCU only
 * switches the backlight (REG_PWM 0x00 is off, 0xff is on, every other value
 * is ignored), so brightness levels are made by switching it on and off once
 * per period from a kernel thread.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/pm.h>
#include <linux/sched.h>

#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>

#define RPI_DSI_DRIVER_NAME "rpi-ts-dsi"

/* Set by the package build, so the loaded module can be told from the stock one. */
#ifndef FYSETC_VERSION
#define FYSETC_VERSION "unpackaged"
#endif

/* Brightness in percent; RPI_BL_MAX is steady on, 0 is off. */
#define RPI_BL_MAX		100
#define RPI_BL_NAME		"fysetc-backlight"

static unsigned int pwm_period_us = 5000;
module_param(pwm_period_us, uint, 0644);
MODULE_PARM_DESC(pwm_period_us,
		 "Backlight dimming period in us, 2000..20000 (default 5000 = 200 Hz)");

static unsigned int pwm_min_us = 500;
module_param(pwm_min_us, uint, 0644);
MODULE_PARM_DESC(pwm_min_us,
		 "Shortest backlight on or off time per period in us, 500..2000 (default 500)");

/* I2C registers of the Atmel microcontroller. */
enum REG_ADDR {
	REG_ID = 0x80,
	REG_PORTA, /* BIT(2) for horizontal flip, BIT(3) for vertical flip */
	REG_PORTB,
	REG_PORTC,
	REG_PORTD,
	REG_POWERON,
	REG_PWM,
	REG_DDRA,
	REG_DDRB,
	REG_DDRC,
	REG_DDRD,
	REG_TEST,
	REG_WR_ADDRL,
	REG_WR_ADDRH,
	REG_READH,
	REG_READL,
	REG_WRITEH,
	REG_WRITEL,
	REG_ID2,
};

/* DSI D-PHY Layer Registers */
#define D0W_DPHYCONTTX		0x0004
#define CLW_DPHYCONTRX		0x0020
#define D0W_DPHYCONTRX		0x0024
#define D1W_DPHYCONTRX		0x0028
#define COM_DPHYCONTRX		0x0038
#define CLW_CNTRL		0x0040
#define D0W_CNTRL		0x0044
#define D1W_CNTRL		0x0048
#define DFTMODE_CNTRL		0x0054

/* DSI PPI Layer Registers */
#define PPI_STARTPPI		0x0104
#define PPI_BUSYPPI		0x0108
#define PPI_LINEINITCNT		0x0110
#define PPI_LPTXTIMECNT		0x0114
#define PPI_CLS_ATMR		0x0140
#define PPI_D0S_ATMR		0x0144
#define PPI_D1S_ATMR		0x0148
#define PPI_D0S_CLRSIPOCOUNT	0x0164
#define PPI_D1S_CLRSIPOCOUNT	0x0168
#define CLS_PRE			0x0180
#define D0S_PRE			0x0184
#define D1S_PRE			0x0188
#define CLS_PREP		0x01A0
#define D0S_PREP		0x01A4
#define D1S_PREP		0x01A8
#define CLS_ZERO		0x01C0
#define D0S_ZERO		0x01C4
#define D1S_ZERO		0x01C8
#define PPI_CLRFLG		0x01E0
#define PPI_CLRSIPO		0x01E4
#define HSTIMEOUT		0x01F0
#define HSTIMEOUTENABLE		0x01F4

/* DSI Protocol Layer Registers */
#define DSI_STARTDSI		0x0204
#define DSI_BUSYDSI		0x0208
#define DSI_LANEENABLE		0x0210
# define DSI_LANEENABLE_CLOCK		BIT(0)
# define DSI_LANEENABLE_D0		BIT(1)
# define DSI_LANEENABLE_D1		BIT(2)

#define DSI_LANESTATUS0		0x0214
#define DSI_LANESTATUS1		0x0218
#define DSI_INTSTATUS		0x0220
#define DSI_INTMASK		0x0224
#define DSI_INTCLR		0x0228
#define DSI_LPTXTO		0x0230
#define DSI_MODE		0x0260
#define DSI_PAYLOAD0		0x0268
#define DSI_PAYLOAD1		0x026C
#define DSI_SHORTPKTDAT		0x0270
#define DSI_SHORTPKTREQ		0x0274
#define DSI_BTASTA		0x0278
#define DSI_BTACLR		0x027C

/* DSI General Registers */
#define DSIERRCNT		0x0300
#define DSISIGMOD		0x0304

/* DSI Application Layer Registers */
#define APLCTRL			0x0400
#define APLSTAT			0x0404
#define APLERR			0x0408
#define PWRMOD			0x040C
#define RDPKTLN			0x0410
#define PXLFMT			0x0414
#define MEMWRCMD		0x0418

/* LCDC/DPI Host Registers */
#define LCDCTRL			0x0420
#define HSR			0x0424
#define HDISPR			0x0428
#define VSR			0x042C
#define VDISPR			0x0430
#define VFUEN			0x0434

/* DBI-B Host Registers */
#define DBIBCTRL		0x0440

/* SPI Master Registers */
#define SPICMR			0x0450
#define SPITCR			0x0454

/* System Controller Registers */
#define SYSSTAT			0x0460
#define SYSCTRL			0x0464
#define SYSPLL1			0x0468
#define SYSPLL2			0x046C
#define SYSPLL3			0x0470
#define SYSPMCTRL		0x047C

/* GPIO Registers */
#define GPIOC			0x0480
#define GPIOO			0x0484
#define GPIOI			0x0488

/* I2C Registers */
#define I2CCLKCTRL		0x0490

/* Chip/Rev Registers */
#define IDREG			0x04A0

/* Debug Registers */
#define WCMDQUEUE		0x0500
#define RCMDQUEUE		0x0504

struct rpi_touchscreen {
	struct drm_panel base;
	struct mipi_dsi_device *dsi;
	struct i2c_client *i2c;
	struct backlight_device *backlight;

	/*
	 * Software dimming. bl_lock serialises REG_PWM writes and protects
	 * bl_percent: 1..99 while bl_task switches the backlight, 0 while the
	 * backlight is steady on or off.
	 */
	struct mutex bl_lock;
	struct task_struct *bl_task;
	unsigned int bl_percent;
};

static const struct drm_display_mode rpi_touchscreen_modes[] = {
	{
		/* Fysetc 5" DSI panel on BTT Pi2/CB2 (RK3566), verified on hardware:
		 * 800x480, burst video mode, negative H/V sync. hsync_start is kept a
		 * multiple of 3 from 801 so the RGB byte phase stays correct while the
		 * window position trims the horizontal offset (1 unit ~= 1 px, color
		 * repeats every 3 units).
		 */
		.clock = 26101,
		.hdisplay = 800,
		.hsync_start = 855,
		.hsync_end = 857,
		.htotal = 861,
		.vdisplay = 480,
		.vsync_start = 487,
		.vsync_end = 489,
		.vtotal = 510,
		.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
	},
};

static struct rpi_touchscreen *panel_to_ts(struct drm_panel *panel)
{
	return container_of(panel, struct rpi_touchscreen, base);
}

static int rpi_touchscreen_i2c_read(struct rpi_touchscreen *ts, u8 reg)
{
	return i2c_smbus_read_byte_data(ts->i2c, reg);
}

/*
 * The panel MCU does not acknowledge every write, in particular one that
 * closely follows another access (the touch poller reads the same MCU at
 * 0x38). A lost backlight or power write leaves the screen dark, so writes
 * are retried, as the kernel's rpi-panel-attiny-regulator driver does.
 */
#define RPI_I2C_WRITE_TRIES 10

static int rpi_touchscreen_i2c_write(struct rpi_touchscreen *ts,
				     u8 reg, u8 val)
{
	int ret, i;

	for (i = 0; i < RPI_I2C_WRITE_TRIES; i++) {
		ret = i2c_smbus_write_byte_data(ts->i2c, reg, val);
		/* A timeout means a hung bus: retrying only blocks longer. */
		if (!ret || ret == -ETIMEDOUT)
			break;
		usleep_range(1000, 2000);
	}
	if (ret)
		dev_err(&ts->i2c->dev, "I2C write 0x%02x to 0x%02x failed: %d\n",
			val, reg, ret);

	return ret;
}

static int rpi_touchscreen_write(struct rpi_touchscreen *ts, u16 reg, u32 val)
{
	u8 msg[] = {
		reg,
		reg >> 8,
		val,
		val >> 8,
		val >> 16,
		val >> 24,
	};

	ssize_t ret;

	ret = mipi_dsi_generic_write(ts->dsi, msg, sizeof(msg));
	if (ret < 0)
		dev_err_ratelimited(&ts->i2c->dev,
				    "DSI write to 0x%04x failed: %zd\n", reg, ret);

	return 0;
}

static int rpi_touchscreen_disable(struct drm_panel *panel)
{
	struct rpi_touchscreen *ts = panel_to_ts(panel);

	/* The DRM core has already switched the backlight off. */
	rpi_touchscreen_i2c_write(ts, REG_POWERON, 0);
	udelay(1);

	return 0;
}

static int rpi_touchscreen_noop(struct drm_panel *panel)
{
	return 0;
}

static int rpi_touchscreen_prepare(struct drm_panel *panel)
{
	struct rpi_touchscreen *ts = panel_to_ts(panel);
	int i;

	rpi_touchscreen_i2c_write(ts, REG_POWERON, 1);
	/* Wait for nPWRDWN to go low to indicate poweron is done. */
	for (i = 0; i < 100; i++) {
		if (rpi_touchscreen_i2c_read(ts, REG_PORTB) & 1)
			break;
	}

	rpi_touchscreen_write(ts, DSI_LANEENABLE,
			      DSI_LANEENABLE_CLOCK |
			      DSI_LANEENABLE_D0);
	rpi_touchscreen_write(ts, PPI_D0S_CLRSIPOCOUNT, 0x05);
	rpi_touchscreen_write(ts, PPI_D1S_CLRSIPOCOUNT, 0x05);
	rpi_touchscreen_write(ts, PPI_D0S_ATMR, 0x00);
	rpi_touchscreen_write(ts, PPI_D1S_ATMR, 0x00);
	rpi_touchscreen_write(ts, PPI_LPTXTIMECNT, 0x03);

	rpi_touchscreen_write(ts, SPICMR, 0x00);
	rpi_touchscreen_write(ts, LCDCTRL, 0x00100150);
	rpi_touchscreen_write(ts, SYSCTRL, 0x040f);
	msleep(100);

	rpi_touchscreen_write(ts, PPI_STARTPPI, 0x01);
	rpi_touchscreen_write(ts, DSI_STARTDSI, 0x01);
	msleep(100);

	return 0;
}

static int rpi_touchscreen_enable(struct drm_panel *panel)
{
	struct rpi_touchscreen *ts = panel_to_ts(panel);

	/* The DRM core switches the backlight on after this returns. */

	/* Default to the same orientation as the closed source
	 * firmware used for the panel.  Runtime rotation
	 * configuration will be supported using VC4's plane
	 * orientation bits.
	 */
	rpi_touchscreen_i2c_write(ts, REG_PORTA, BIT(2));

	return 0;
}

static int rpi_touchscreen_get_modes(struct drm_panel *panel,
				     struct drm_connector *connector)
{
	unsigned int i, num = 0;
	static const u32 bus_format = MEDIA_BUS_FMT_RGB888_1X24;

	for (i = 0; i < ARRAY_SIZE(rpi_touchscreen_modes); i++) {
		const struct drm_display_mode *m = &rpi_touchscreen_modes[i];
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, m);
		if (!mode) {
			dev_err(panel->dev, "failed to add mode %ux%u@%u\n",
				m->hdisplay, m->vdisplay,
				drm_mode_vrefresh(m));
			continue;
		}

		mode->type |= DRM_MODE_TYPE_DRIVER;

		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;

		drm_mode_set_name(mode);

		drm_mode_probed_add(connector, mode);
		num++;
	}

	connector->display_info.bpc = 8;
	/* 5" 800x480 active area: 108.0 x 64.8 mm */
	connector->display_info.width_mm = 108;
	connector->display_info.height_mm = 65;
	drm_display_info_set_bus_formats(&connector->display_info,
					 &bus_format, 1);

	return num;
}

/*
 * Period, on-time and shortest phase for a brightness in percent, from the
 * module parameters.
 */
static void rpi_touchscreen_bl_timing(unsigned int percent, u64 *period_ns,
				      u64 *on_ns, u64 *shortest_ns)
{
	u64 period = clamp(READ_ONCE(pwm_period_us), 2000U, 20000U);
	u64 shortest = clamp(READ_ONCE(pwm_min_us), 500U, 2000U);
	u64 on = div_u64(period * percent, 100);

	/*
	 * A write takes about 0.4 ms on the 100 kHz bus, so neither phase can
	 * be shorter than that: very low and very high levels are limited.
	 */
	shortest = min(shortest, period / 4);
	on = clamp(on, shortest, period - shortest);

	*period_ns = period * NSEC_PER_USEC;
	*on_ns = on * NSEC_PER_USEC;
	*shortest_ns = shortest * NSEC_PER_USEC;
}

/* Sleep until an absolute time, or until the thread is asked to stop. */
static void rpi_touchscreen_bl_sleep_until(ktime_t t)
{
	for (;;) {
		set_current_state(TASK_IDLE);
		if (kthread_should_stop())
			break;
		if (!schedule_hrtimeout_range(&t, 0, HRTIMER_MODE_ABS))
			break;
	}
	__set_current_state(TASK_RUNNING);
}

/*
 * One switching edge. At most one immediate retry, and none after a timeout
 * (hung bus): a late edge is worse than a lost one.
 */
static int rpi_touchscreen_bl_edge(struct rpi_touchscreen *ts, u8 val)
{
	int ret = 0;

	mutex_lock(&ts->bl_lock);
	/* Not once a steady level was set: its write has to stay the last one. */
	if (ts->bl_percent && !kthread_should_stop()) {
		ret = i2c_smbus_write_byte_data(ts->i2c, REG_PWM, val);
		if (ret && ret != -ETIMEDOUT)
			ret = i2c_smbus_write_byte_data(ts->i2c, REG_PWM, val);
	}
	mutex_unlock(&ts->bl_lock);

	if (ret)
		dev_warn_ratelimited(&ts->i2c->dev,
				     "backlight switching write failed: %d\n", ret);

	return ret;
}

/* Pause between the end of the on write and the start of the off write. */
#define RPI_BL_WRITE_GAP_NS	(150 * NSEC_PER_USEC)

static int rpi_touchscreen_bl_thread(void *data)
{
	struct rpi_touchscreen *ts = data;
	ktime_t next = ktime_get();

	/*
	 * Edge timing decides the brightness, so run ahead of normal tasks.
	 * The thread sleeps between the edges and during the transfers.
	 */
	sched_set_fifo_low(current);

	while (!kthread_should_stop()) {
		unsigned int percent = READ_ONCE(ts->bl_percent);
		u64 period_ns, on_ns, shortest_ns;
		ktime_t now, off;
		int ret;

		if (!percent) {
			/* Steady on or off: wait for a dimmed level. */
			set_current_state(TASK_IDLE);
			if (!READ_ONCE(ts->bl_percent) && !kthread_should_stop())
				schedule();
			__set_current_state(TASK_RUNNING);
			next = ktime_get();
			continue;
		}

		rpi_touchscreen_bl_timing(percent, &period_ns, &on_ns,
					  &shortest_ns);

		/*
		 * Late (bus busy with the touch poller, or hung): move the
		 * whole cycle instead of shortening it or catching up.
		 */
		rpi_touchscreen_bl_sleep_until(next);
		now = ktime_get();
		if (ktime_after(now, ktime_add_ns(next, shortest_ns / 2)))
			next = now;

		ret = rpi_touchscreen_bl_edge(ts, 0xff);
		if (ret != -ETIMEDOUT) {
			off = ktime_add_ns(ktime_get(), RPI_BL_WRITE_GAP_NS);
			if (ktime_before(off, ktime_add_ns(next, on_ns)))
				off = ktime_add_ns(next, on_ns);
			rpi_touchscreen_bl_sleep_until(off);
			ret = rpi_touchscreen_bl_edge(ts, 0x00);
		}
		next = ktime_add_ns(next, period_ns);

		/* Hung bus: do not occupy it and bl_lock with timed-out writes. */
		if (ret == -ETIMEDOUT)
			rpi_touchscreen_bl_sleep_until(ktime_add_ms(ktime_get(),
								    MSEC_PER_SEC));
	}

	return 0;
}

static void rpi_touchscreen_bl_stop(void *data)
{
	struct rpi_touchscreen *ts = data;

	kthread_stop(ts->bl_task);

	/* A dimmed backlight may have stopped in its off phase. */
	if (ts->bl_percent)
		rpi_touchscreen_i2c_write(ts, REG_PWM, 0xff);
}

static int rpi_touchscreen_bl_update_status(struct backlight_device *bl)
{
	struct rpi_touchscreen *ts = bl_get_data(bl);
	unsigned int level = backlight_get_brightness(bl);
	bool dimmed = level > 0 && level < RPI_BL_MAX;
	int ret = 0;

	mutex_lock(&ts->bl_lock);
	WRITE_ONCE(ts->bl_percent, dimmed ? level : 0);
	if (!dimmed)
		ret = rpi_touchscreen_i2c_write(ts, REG_PWM, level ? 0xff : 0);
	mutex_unlock(&ts->bl_lock);

	if (dimmed)
		wake_up_process(ts->bl_task);

	return ret;
}

static const struct backlight_ops rpi_touchscreen_bl_ops = {
	.update_status = rpi_touchscreen_bl_update_status,
};

static const struct drm_panel_funcs rpi_touchscreen_funcs = {
	.disable = rpi_touchscreen_disable,
	.unprepare = rpi_touchscreen_noop,
	.prepare = rpi_touchscreen_prepare,
	.enable = rpi_touchscreen_enable,
	.get_modes = rpi_touchscreen_get_modes,
};

static int rpi_touchscreen_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct rpi_touchscreen *ts;
	struct device_node *endpoint, *dsi_host_node;
	struct mipi_dsi_host *host;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = RPI_BL_MAX,
		.brightness = RPI_BL_MAX,
		/* Off until the DRM core enables the panel: no dimming before. */
		.power = BACKLIGHT_POWER_OFF,
	};
	int ver, ret;
	struct mipi_dsi_device_info info = {
		.type = RPI_DSI_DRIVER_NAME,
		.channel = 0,
		.node = NULL,
	};

	ts = devm_drm_panel_alloc(dev, __typeof(*ts), base,
				  &rpi_touchscreen_funcs,
				  DRM_MODE_CONNECTOR_DSI);

	if (IS_ERR(ts))
		return PTR_ERR(ts);

	i2c_set_clientdata(i2c, ts);

	ts->i2c = i2c;

	ver = rpi_touchscreen_i2c_read(ts, REG_ID);
	if (ver < 0) {
		dev_err(dev, "Atmel I2C read failed: %d\n", ver);
		return -ENODEV;
	}

	switch (ver) {
	case 0xde: /* ver 1 */
	case 0xc3: /* ver 2 */
		break;
	default:
		dev_err(dev, "Unknown Atmel firmware revision: 0x%02x\n", ver);
		return -ENODEV;
	}

	/* Turn off at boot, so we can cleanly sequence powering on. */
	rpi_touchscreen_i2c_write(ts, REG_POWERON, 0);

	/* Look up the DSI host.  It needs to probe before we do. */
	endpoint = of_graph_get_endpoint_by_regs(dev->of_node, 0, -1);
	if (!endpoint)
		return -ENODEV;

	dsi_host_node = of_graph_get_remote_port_parent(endpoint);
	if (!dsi_host_node)
		goto error;

	host = of_find_mipi_dsi_host_by_node(dsi_host_node);
	of_node_put(dsi_host_node);
	if (!host) {
		of_node_put(endpoint);
		return -EPROBE_DEFER;
	}

	info.node = of_graph_get_remote_port(endpoint);
	if (!info.node)
		goto error;

	of_node_put(endpoint);

	/*
	 * The DRM core switches the backlight with the panel. Set up after the
	 * DSI host lookup, so a deferred probe does not create and remove the
	 * device. The dimming thread is created first: devres then stops it
	 * after the backlight device is gone.
	 */
	mutex_init(&ts->bl_lock);
	ts->bl_task = kthread_run(rpi_touchscreen_bl_thread, ts, "fysetc-bl");
	if (IS_ERR(ts->bl_task)) {
		of_node_put(info.node);
		return dev_err_probe(dev, PTR_ERR(ts->bl_task),
				     "failed to start backlight thread\n");
	}
	ret = devm_add_action_or_reset(dev, rpi_touchscreen_bl_stop, ts);
	if (ret) {
		of_node_put(info.node);
		return ret;
	}

	/*
	 * Not named after the device as up to 1.5: user space may have saved
	 * a brightness of 1 for the old on/off device, which would be restored
	 * here as nearly dark.
	 */
	ts->backlight = devm_backlight_device_register(dev, RPI_BL_NAME, dev, ts,
						       &rpi_touchscreen_bl_ops,
						       &props);
	if (IS_ERR(ts->backlight)) {
		of_node_put(info.node);
		return dev_err_probe(dev, PTR_ERR(ts->backlight),
				     "failed to register backlight\n");
	}
	ts->base.backlight = ts->backlight;

	ts->dsi = mipi_dsi_device_register_full(host, &info);
	if (IS_ERR(ts->dsi)) {
		dev_err(dev, "DSI device registration failed: %ld\n",
			PTR_ERR(ts->dsi));
		return PTR_ERR(ts->dsi);
	}

	/* This appears last, as it's what will unblock the DSI host
	 * driver's component bind function.
	 */
	drm_panel_add(&ts->base);

	return 0;

error:
	of_node_put(endpoint);
	return -ENODEV;
}

static void rpi_touchscreen_remove(struct i2c_client *i2c)
{
	struct rpi_touchscreen *ts = i2c_get_clientdata(i2c);

	mipi_dsi_detach(ts->dsi);

	drm_panel_remove(&ts->base);

	mipi_dsi_device_unregister(ts->dsi);
}

static int rpi_touchscreen_dsi_probe(struct mipi_dsi_device *dsi)
{
	int ret;

	dsi->mode_flags = (MIPI_DSI_MODE_VIDEO |
			   MIPI_DSI_MODE_VIDEO_BURST |
			   MIPI_DSI_MODE_LPM);
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 1;

	ret = mipi_dsi_attach(dsi);

	if (ret)
		dev_err(&dsi->dev, "failed to attach dsi to host: %d\n", ret);

	return ret;
}

static struct mipi_dsi_driver rpi_touchscreen_dsi_driver = {
	.driver.name = RPI_DSI_DRIVER_NAME,
	.probe = rpi_touchscreen_dsi_probe,
};

static const struct of_device_id rpi_touchscreen_of_ids[] = {
	{ .compatible = "raspberrypi,7inch-touchscreen-panel" },
	{ } /* sentinel */
};
MODULE_DEVICE_TABLE(of, rpi_touchscreen_of_ids);

static struct i2c_driver rpi_touchscreen_driver = {
	.driver = {
		.name = "rpi_touchscreen",
		.of_match_table = rpi_touchscreen_of_ids,
	},
	.probe = rpi_touchscreen_probe,
	.remove = rpi_touchscreen_remove,
};

static int __init rpi_touchscreen_init(void)
{
	mipi_dsi_driver_register(&rpi_touchscreen_dsi_driver);
	return i2c_add_driver(&rpi_touchscreen_driver);
}
module_init(rpi_touchscreen_init);

static void __exit rpi_touchscreen_exit(void)
{
	i2c_del_driver(&rpi_touchscreen_driver);
	mipi_dsi_driver_unregister(&rpi_touchscreen_dsi_driver);
}
module_exit(rpi_touchscreen_exit);

MODULE_AUTHOR("Eric Anholt <eric@anholt.net>");
MODULE_DESCRIPTION("Raspberry Pi 7-inch touchscreen driver (Fysetc 5-inch variant)");
MODULE_VERSION(FYSETC_VERSION);
MODULE_LICENSE("GPL v2");
