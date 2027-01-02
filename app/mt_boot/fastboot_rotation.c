/* TALIH-PD1: the populated gsensor is an MXC665X on AP I2C1, not the
 * alternative BMA device at the DT node's unit address. */
#include <stdint.h>
#include "fastboot_ui.h"
#ifndef FB_UI_HOST
#include <debug.h>
#include <printf.h>
#include <platform/mt_typedefs.h>
#include <platform/mt_i2c.h>
#include "fastboot.h"
#endif

#define MXC_XOUT 0x03
#define MXC_CTRL 0x0d
#define MXC_ID 0x0e
#define MXC_ACTIVE 0x40
#define SAMPLE_MS 125U

static int enabled, restore_ctrl, pending = -1;
static unsigned samples, errors;
static uint8_t saved_ctrl;
static uint32_t last_sample;
static char gravity[32];

#ifndef FB_UI_HOST
static int mxc_read(uint8_t reg, uint8_t *data, unsigned len)
{
	mt_i2c bus = { .id = I2C1, .addr = 0x15, .mode = FS_MODE, .speed = 400,
		       .st_rs = I2C_TRANS_REPEATED_START };
	data[0] = reg;
	return i2c_write_read(&bus, data, 1, len);
}

static int mxc_ctrl(uint8_t value)
{
	mt_i2c bus = { .id = I2C1, .addr = 0x15, .mode = FS_MODE, .speed = 400 };
	uint8_t data[] = { MXC_CTRL, value };
	return i2c_write(&bus, data, sizeof(data));
}
#endif

void fb_ui_shutdown(void)
{
	enabled = 0;
	if (restore_ctrl && !mxc_ctrl(saved_ctrl))
		restore_ctrl = 0;
}

void fb_rotation_init(uint32_t now)
{
	uint8_t id;
	last_sample = now;
	pending = -1;
	samples = errors = 0;
	snprintf(gravity, sizeof(gravity), "unavailable");
	if (mxc_read(MXC_ID, &id, 1) || (id & 0x3e) != 0x02 ||
	    mxc_read(MXC_CTRL, &saved_ctrl, 1))
		return;
	/* Match the kernel's +/-8g setting; save and restore the original mode. */
	if (saved_ctrl != MXC_ACTIVE) {
		restore_ctrl = 1;
		if (mxc_ctrl(MXC_ACTIVE)) {
			fb_ui_shutdown();
			return;
		}
	}
	enabled = 1;
	snprintf(gravity, sizeof(gravity), "warming up");
}

const char *fb_rotation_gravity(void)
{
	return gravity;
}

static int axis(const uint8_t *p)
{
	return (int16_t)((p[0] << 8) | p[1]) / 16;
}

/* At about 35 degrees from flat, tan(tilt)^2 reaches 1/2. Keep a
 * narrow dead band on either side of the X/Y diagonal to avoid chatter. */
static int orientation(int x, int y, int z)
{
	int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
	int plane2 = x * x + y * y;
	int g2 = plane2 + z * z;

	if (g2 < 128 * 128 || g2 > 350 * 350 || 2 * plane2 < z * z)
		return -1;
	if (ax >= 110 && ax * 9 > ay * 10)
		return x > 0 ? 90 : 270;
	if (ay >= 110 && ay * 9 > ax * 10)
		return y > 0 ? 0 : 180;
	return -1;
}

int fb_rotation_poll(uint32_t now, int current)
{
	uint8_t data[6];
	int x, y, z, angle;
	uint32_t elapsed = now - last_sample;

	if (!enabled || elapsed < SAMPLE_MS)
		return current;
	if (elapsed > 2 * SAMPLE_MS)
		samples = 0;
	last_sample = now;
	if (mxc_read(MXC_XOUT, data, sizeof(data))) {
		samples = 0;
		if (++errors >= 3) {
			fb_ui_shutdown();
			snprintf(gravity, sizeof(gravity), "unavailable");
			return 90;
		}
		return current;
	}
	errors = 0;
	x = axis(data);
	y = axis(data + 2);
	z = axis(data + 4);
	snprintf(gravity, sizeof(gravity), "%d,%d,%d", x, y, z);
	angle = orientation(x, y, z);
	if (pending != angle || angle == current || angle < 0) {
		pending = angle;
		samples = 0;
	}
	if (angle >= 0 && angle != current && ++samples >= 4) {
		samples = 0;
		return angle;
	}
	return current;
}
