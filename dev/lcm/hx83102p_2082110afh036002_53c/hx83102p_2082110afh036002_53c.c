/*
 * hx83102p_2082110afh036002_53c.c - LK driver for the TALIH-PD1 (tb8788p1_64_wifi) LCD.
 *
 * Himax HX83102P TDDI, 1600x2176, 4-lane DSI video mode, behind an ITE IT6112
 * MIPI bridge on I2C3 @0x56. The bridge comes up first: its rails are
 * power-cycled and its register table replayed before the panel init is sent,
 * otherwise it keeps stale state, NACKs and the panel stays dark.
 *
 * Ported from the kernel LCM driver of the same name in fumorn/TALIH-PD1-Kernel
 * (drivers/misc/mediatek/lcm/): the stock panel table without the page-0x82
 * writes that stop HX83102 TDDI touch scanning.
 */
#include <string.h>

#include <lcm_drv.h>
#include <platform/mt_gpio.h>
#include <platform/mt_i2c.h>
#include <platform/ddp_hal.h>

#include "it6112_panel.h"

/* Stock LK lcm_init calls 0x560117cc(DISP_MODULE_DSI0, NULL, 1), which
 * sets DSI_PHY_LCCON.LC_HS_TX_EN before the bridge and panel init. */
extern void DSI_clk_HS_mode(DISP_MODULE_ENUM module, void *cmdq, bool enter);

#define FRAME_WIDTH  (1600)
#define FRAME_HEIGHT (2176)

/* tb8788p1 panel GPIOs, from the dtbo "elink,lcm" node. */
#define LCM_GPIO_DVDD    55
#define LCM_GPIO_AVDD    70
#define LCM_GPIO_EXT_PWR 86
#define LCM_GPIO_TS_RST  158
#define LCM_GPIO_RST     45 /* TDDI whole-chip reset */
#define LCM_GPIO_BL      18

#define IT6112_I2C_ID   I2C3
#define IT6112_I2C_ADDR 0x56

/* AW37503/OCP2138 LCD bias on I2C1 @0x3e (DTBO aw37503@3e). */
#define OCP2138_I2C_ID   I2C1
#define OCP2138_I2C_ADDR 0x3e
#define LCM_GPIO_OUTP    22
#define LCM_GPIO_OUTN    21

#define GPIO_OUT_ONE 1
#define GPIO_OUT_ZERO 0

#define LCM_LOGI(fmt, ...) dprintf(INFO, "[LK/LCM] " fmt, ##__VA_ARGS__)

static LCM_UTIL_FUNCS lcm_util;

#define MDELAY(n)       (lcm_util.mdelay(n))
#define UDELAY(n)       (lcm_util.udelay(n))
#define dsi_set_cmdq(pdata, queue_size, force_update) \
	lcm_util.dsi_set_cmdq((pdata), (queue_size), (force_update))
#define read_reg_v2(cmd, buffer, buffer_size) \
	lcm_util.dsi_dcs_read_lcm_reg_v2((cmd), (buffer), (buffer_size))

static void lcm_set_gpio_output(unsigned int gpio, unsigned int output)
{
	/* Stock passes the pin with the "decrypted" magic bit set; without it
	 * the GPIO layer prints a warning before masking it off again. */
	gpio |= 0x80000000u;
	mt_set_gpio_mode(gpio, GPIO_MODE_00);
	mt_set_gpio_dir(gpio, GPIO_DIR_OUT);
	mt_set_gpio_out(gpio, output);
}

static void it6112_fill_i2c(struct mt_i2c_t *i2c)
{
	memset(i2c, 0, sizeof(*i2c));
	i2c->id = IT6112_I2C_ID;
	/* The driver shifts the 7-bit address itself. */
	i2c->addr = IT6112_I2C_ADDR;
	i2c->mode = FS_MODE;
	i2c->speed = 400;
}

static int it6112_write(const unsigned char *buf, unsigned int len)
{
	struct mt_i2c_t i2c;

	it6112_fill_i2c(&i2c);
	return i2c_write(&i2c, (unsigned char *)buf, len) == I2C_OK ? 0 : -1;
}

static int it6112_write_retry(const unsigned char *buf, unsigned int len, int attempts)
{
	int i, ret;

	for (i = 0; i < attempts; i++) {
		ret = it6112_write(buf, len);
		if (!ret)
			return 0;
		if (i + 1 < attempts)
			MDELAY(2);
	}
	return -1;
}

static int it6112_read_regs(unsigned char reg, unsigned char *buf, unsigned int len)
{
	struct mt_i2c_t i2c;
	unsigned char tmp[4];

	if (len == 0 || len > sizeof(tmp))
		return -1;
	memset(tmp, 0, sizeof(tmp));
	tmp[0] = reg;
	it6112_fill_i2c(&i2c);
	i2c.st_rs = I2C_TRANS_REPEATED_START;
	if (i2c_write_read(&i2c, tmp, 1, len) != I2C_OK)
		return -1;
	memcpy(buf, tmp, len);
	return 0;
}

static int it6112_read_regs_retry(unsigned char reg, unsigned char *buf, unsigned int len)
{
	int i, ret;

	for (i = 0; i < 4; i++) {
		ret = it6112_read_regs(reg, buf, len);
		if (!ret)
			return 0;
		if (i < 3)
			MDELAY(2);
	}
	return -1;
}

static int it6112_write2(unsigned char reg, unsigned char val)
{
	unsigned char buf[2] = { reg, val };

	return it6112_write_retry(buf, 2, 3);
}

/* Same read-modify-write used by stock LK's 0x5601dda4. */
static int it6112_update_bits(unsigned char reg, unsigned char mask,
			      unsigned char val)
{
	unsigned char old;

	if (it6112_read_regs_retry(reg, &old, 1)) {
		LCM_LOGI("it6112: update reg 0x%02x read fail\n", reg);
		return -1;
	}
	return it6112_write2(reg, (old & ~mask) | (val & mask));
}

/*
 * Companion device on the same I2C3 bus at 0x5e. Stock LK's lcm_init
 * (0x5601ea2c + 0x5601e634) initializes it before the 0x56 bridge program;
 * the kernel wake capture only records 0x56 traffic, and the #102 kernel
 * never touches 0x5e at all. Under stock LK this state stays configured
 * across the kernel handoff, so the kernel replay alone is not enough.
 */
#define IT6112_AUX_I2C_ADDR 0x5e

static void it6112_fill_aux_i2c(struct mt_i2c_t *i2c)
{
	memset(i2c, 0, sizeof(*i2c));
	i2c->id = IT6112_I2C_ID;
	i2c->addr = IT6112_AUX_I2C_ADDR;
	i2c->mode = FS_MODE;
	i2c->speed = 400;
}

static int it6112_aux_write(unsigned char reg, unsigned char val)
{
	struct mt_i2c_t i2c;
	unsigned char buf[2] = { reg, val };
	int i, ret;

	for (i = 0; i < 2; i++) {
		it6112_fill_aux_i2c(&i2c);
		ret = i2c_write(&i2c, buf, sizeof(buf));
		if (ret == I2C_OK)
			return 0;
		MDELAY(2);
	}
	LCM_LOGI("it6112: aux(0x5e) write reg 0x%02x failed\n", reg);
	return -1;
}

static int it6112_aux_read(unsigned char reg, unsigned char *val)
{
	struct mt_i2c_t i2c;
	unsigned char r = reg;
	int i, ret;

	for (i = 0; i < 2; i++) {
		it6112_fill_aux_i2c(&i2c);
		ret = i2c_write(&i2c, &r, 1);
		if (ret == I2C_OK)
			ret = i2c_read(&i2c, val, 1);
		if (ret == I2C_OK)
			return 0;
		MDELAY(2);
	}
	LCM_LOGI("it6112: aux(0x5e) read reg 0x%02x failed\n", reg);
	return -1;
}

static int it6112_aux_update_bits(unsigned char reg, unsigned char mask,
				  unsigned char val)
{
	unsigned char old;

	if (it6112_aux_read(reg, &old))
		return -1;
	return it6112_aux_write(reg, (old & ~mask) | (val & mask));
}

/*
 * Stock LK lcm_init prologue: 0x5601ea2c (0x56/0x5e handshake) followed by
 * 0x5601e634 (0x5e register program). The values come from the static board
 * config at 0x560abc38 in the stock LK image.
 */
static void it6112_aux_init(void)
{
	unsigned char wbuf[2];
	unsigned char v;
	int errors = 0;

	/* 0x5601ea2c */
	if (!it6112_read_regs(0x06, &v, 1)) {
		wbuf[0] = 0x06;
		wbuf[1] = v & 0xfd;
		it6112_write_retry(wbuf, 2, 2);
	}
	MDELAY(2);
	if (!it6112_aux_read(0x05, &v))
		it6112_aux_write(0x05, v & 0xf0);
	if (!it6112_read_regs(0x05, &v, 1)) {
		wbuf[0] = 0x05;
		wbuf[1] = v & 0x33;
		it6112_write_retry(wbuf, 2, 2);
	}
	MDELAY(2);

	/* 0x5601e634 */
	errors += it6112_aux_write(0x09, 0xff) ? 1 : 0;
	errors += it6112_aux_write(0x0a, 0xff) ? 1 : 0;
	errors += it6112_aux_write(0x0b, 0x3f) ? 1 : 0;
	errors += it6112_aux_write(0x05, 0x03) ? 1 : 0;
	errors += it6112_aux_write(0x05, 0x00) ? 1 : 0;
	errors += it6112_aux_update_bits(0x0c, 0x0f, 0x03) ? 1 : 0;
	errors += it6112_aux_update_bits(0x11, 0x01, 0x01) ? 1 : 0;
	errors += it6112_aux_update_bits(0x18, 0xff, 0x43) ? 1 : 0;
	errors += it6112_aux_update_bits(0x19, 0xf3, 0x03) ? 1 : 0;
	errors += it6112_aux_update_bits(0x20, 0xf7, 0x03) ? 1 : 0;
	errors += it6112_aux_update_bits(0x21, 0x08, 0x08) ? 1 : 0;
	errors += it6112_aux_update_bits(0x44, 0x22, 0x22) ? 1 : 0;
	errors += it6112_aux_write(0x27, 0x3e) ? 1 : 0;
	errors += it6112_aux_write(0x72, 0x07) ? 1 : 0;
	errors += it6112_aux_update_bits(0x8a, 0x07, 0x02) ? 1 : 0;
	errors += it6112_aux_update_bits(0xa0, 0x01, 0x01) ? 1 : 0;
	errors += it6112_aux_update_bits(0x80, 0x3f, 0x07) ? 1 : 0;
	errors += it6112_aux_write(0x30, 0xdd) ? 1 : 0;
	errors += it6112_aux_write(0x31, 0xee) ? 1 : 0;
	LCM_LOGI("it6112: aux(0x5e) init done, %d errors\n", errors);
	if (!it6112_aux_read(0x05, &v))
		LCM_LOGI("it6112: aux(0x5e) reg05=0x%02x\n", v);
}

/*
 * Stock LK tail (0x5601e36c): test 0x56 reg 0x0e bit mask 0x27, read 0x5e
 * reg 0x0d for telemetry, and toggle 0x56 reg 0x05 bits 1/2 until settled.
 * Finally clear 0x56 reg 0x06 bit 2.
 */
static void it6112_link_check(void)
{
	unsigned char v;
	unsigned int i;

	for (i = 0; i < 10; i++) {
		if (it6112_read_regs_retry(0x0e, &v, 1) || !(v & 0x27))
			break;
		it6112_aux_read(0x0d, &v);
		if (!it6112_read_regs_retry(0x05, &v, 1)) {
			it6112_write2(0x05, (v & ~0x06) | 0x06);
			if (!it6112_read_regs_retry(0x05, &v, 1))
				it6112_write2(0x05, v & ~0x06);
			MDELAY(2);
		}
	}
	if (i)
		LCM_LOGI("it6112: link check loop %u iterations\n", i);
	it6112_update_bits(0x06, 0x04, 0x00);
}

/* Stock LK 0x5601d9f0: IT6112 ID is 0x54 0x49 0x12 0x61 at regs 0..3. */
static int it6112_id_check(void)
{
	static const unsigned char id[4] = { 0x54, 0x49, 0x12, 0x61 };
	unsigned char v;
	unsigned int i;
	int ok = 1;

	for (i = 0; i < sizeof(id); i++) {
		if (it6112_read_regs_retry(i, &v, 1)) {
			LCM_LOGI("it6112: id[%u] read fail\n", i);
			ok = 0;
			continue;
		}
		if (v != id[i]) {
			LCM_LOGI("it6112: id[%u] = 0x%02x (expected 0x%02x)\n",
				 i, v, id[i]);
			ok = 0;
		}
	}
	if (!it6112_read_regs_retry(0x04, &v, 1))
		LCM_LOGI("it6112: id %s, reg4=0x%02x\n", ok ? "ok" : "mismatch", v);
	else
		LCM_LOGI("it6112: id %s, reg4 read fail\n", ok ? "ok" : "mismatch");
	return ok;
}

/*
 * Stock LK 0x5601e44c: 0x56 configuration before the panel table. The first
 * update (0x05 bit0=1) is the IT6112 soft reset; it drops its own ACK,
 * exactly like the stock log's single NACK at dev 0x56 addr 0x05 val 0x01.
 */
static void it6112_setup_bridge(void)
{
	unsigned char old = 0;
	unsigned char buf[2];
	int ret, errors = 0;

	if (!it6112_read_regs_retry(0x05, &old, 1)) {
		buf[0] = 0x05;
		buf[1] = (old & ~0x01) | 0x01;
		ret = it6112_write(buf, 2);
		if (ret)
			LCM_LOGI("it6112: soft reset NACK (ignored)\n");
	} else {
		errors++;
	}
	MDELAY(5);

	errors += it6112_update_bits(0x05, 0x20, 0x20) ? 1 : 0;
	errors += it6112_update_bits(0xd0, 0x04, 0x00) ? 1 : 0;
	MDELAY(2);
	errors += it6112_update_bits(0x21, 0x02, 0x02) ? 1 : 0;
	errors += it6112_write2(0x23, 0x00) ? 1 : 0;
	errors += it6112_update_bits(0x24, 0x0f, 0x01) ? 1 : 0;
	errors += it6112_write2(0x25, 0x00) ? 1 : 0;
	errors += it6112_update_bits(0x26, 0x0f, 0x01) ? 1 : 0;
	errors += it6112_update_bits(0x3c, 0x0f, 0x03) ? 1 : 0;
	errors += it6112_update_bits(0x10, 0x20, 0x20) ? 1 : 0;
	errors += it6112_write2(0x22, 0x40) ? 1 : 0;
	errors += it6112_update_bits(0x46, 0xf0, 0xf0) ? 1 : 0;
	errors += it6112_update_bits(0x11, 0x10, 0x00) ? 1 : 0;
	errors += it6112_update_bits(0x10, 0x02, 0x00) ? 1 : 0;
	errors += it6112_update_bits(0x11, 0x08, 0x00) ? 1 : 0;
	errors += it6112_update_bits(0x3c, 0x20, 0x20) ? 1 : 0;
	errors += it6112_update_bits(0x44, 0x04, 0x04) ? 1 : 0;
	errors += it6112_update_bits(0x45, 0x0f, 0x04) ? 1 : 0;
	errors += it6112_update_bits(0x47, 0xf0, 0x10) ? 1 : 0;
	errors += it6112_update_bits(0xb0, 0xff, 0x27) ? 1 : 0;
	MDELAY(2);
	LCM_LOGI("it6112: bridge setup done, %d errors\n", errors);
}

static int it6112_aux_read16(unsigned char reg, unsigned int *val)
{
	unsigned char lo = 0, hi = 0;

	if (it6112_aux_read(reg, &lo) || it6112_aux_read(reg + 1, &hi))
		return -1;
	*val = lo | ((unsigned int)hi << 8);
	return 0;
}

/* Stock LK 0x5601dbe0: telemetry/ADC readback from 0x5e. */
static void it6112_aux_telemetry(void)
{
	static const unsigned char regs[] = {
		0x52, 0x50, 0x54, 0x56, 0x58, 0x5c, 0x5a, 0x5e, 0x60, 0x62
	};
	unsigned int v, sum_a = 0, sum_b = 0, last = 0;
	unsigned int i;
	int errors = 0;

	MDELAY(15);
	for (i = 0; i < sizeof(regs); i++) {
		if (it6112_aux_read16(regs[i], &v)) {
			errors++;
			continue;
		}
		last = v;
		if (i < 4)
			sum_a += v & 0x3fff;
		else if (i < 9)
			sum_b += v & 0x1fff;
	}
	LCM_LOGI("it6112: aux telemetry done, %d errors, sum %u/%u, last 0x%04x\n",
		 errors, sum_a, sum_b, last);
}

/*
 * Stock LK 0x5601e7ec and 0x5601e71c: 0x5e calibration readback. The stock
 * code stores two derived values into its board config; only the register
 * sequence and settling delays matter for display here.
 */
static void it6112_aux_calib(void)
{
	unsigned char v, b95 = 0, b96 = 0, b97 = 0, b9a = 0, b9b = 0;
	unsigned int cal_a = 0, cal_b = 0, div;

	if (!it6112_aux_read(0x94, &v))
		it6112_aux_write(0x94, v | 0x80);
	MDELAY(100);
	if (!it6112_aux_read(0x94, &v))
		it6112_aux_write(0x94, v & 0x7f);
	it6112_aux_read(0x95, &b95);
	it6112_aux_read(0x96, &b96);
	it6112_aux_read(0x97, &b97);
	cal_a = (b95 | ((unsigned int)b96 << 8) |
		 ((unsigned int)b97 << 16)) / 100;

	if (!it6112_aux_read(0x9b, &v))
		it6112_aux_write(0x9b, v | 0x80);
	MDELAY(2);
	if (!it6112_aux_read(0x9b, &v))
		it6112_aux_write(0x9b, v & 0x7f);
	it6112_aux_read(0x9a, &b9a);
	it6112_aux_read(0x9b, &b9b);
	div = b9a + ((b9b & 0x0f) << 8);
	if (div)
		cal_b = (cal_a << 11) / div;
	LCM_LOGI("it6112: aux calib a=%u b=%u\n", cal_a, cal_b);
}

static void it6112_fifo_status(void)
{
	unsigned char v;

	it6112_read_regs(0x7f, &v, 1);
	it6112_read_regs(0x80, &v, 1);
	it6112_read_regs(0x81, &v, 1);
}

/*
 * Stock LK 0x5601de7c: send the 63-entry panel table through the IT6112
 * FIFO. Command entries emit their captured FIFO packet; the two delay
 * entries sleep 120 ms after SLPOUT and 20 ms after DISPON.
 */
static void it6112_panel_send(void)
{
	const struct it6112_panel_op *op;
	unsigned char v = 0;
	unsigned char buf[2];
	unsigned int i, j, errors = 0;
	int bit5;

	if (it6112_read_regs_retry(0x05, &v, 1)) {
		errors++;
		bit5 = 0;
	} else {
		bit5 = (v & 0x20) != 0;
	}
	LCM_LOGI("it6112: panel send reg05=0x%02x bit5=%d\n", v, bit5);

	if (!bit5) {
		buf[0] = 0x3d; buf[1] = 0x00; errors += it6112_write(buf, 2) ? 1 : 0;
		buf[0] = 0x3e; buf[1] = 0x10; errors += it6112_write(buf, 2) ? 1 : 0;
		buf[0] = 0x3f; buf[1] = 0x90; errors += it6112_write(buf, 2) ? 1 : 0;
	} else {
		errors += it6112_update_bits(0x70, 0x04, 0x04) ? 1 : 0;
		buf[0] = 0x3d; buf[1] = 0x00; errors += it6112_write(buf, 2) ? 1 : 0;
		buf[0] = 0x3e; buf[1] = 0x00; errors += it6112_write(buf, 2) ? 1 : 0;
		buf[0] = 0x3f; buf[1] = 0x30; errors += it6112_write(buf, 2) ? 1 : 0;
	}

	for (i = 0; i < IT6112_PANEL_OP_N; i++) {
		op = &it6112_panel_ops[i];
		if (op->delay_ms) {
			MDELAY(op->delay_ms);
			continue;
		}
		for (j = 0; j < op->fifo_len; j++) {
			buf[0] = 0x73;
			buf[1] = op->fifo[j];
			if (it6112_write(buf, 2)) {
				errors++;
				if (errors <= 8)
					LCM_LOGI("it6112: fifo byte %u op %u failed\n", j, i);
			}
		}
		buf[0] = 0x74; buf[1] = op->reg74;
		if (it6112_write(buf, 2))
			errors++;
		buf[0] = 0x75; buf[1] = op->reg75;
		if (it6112_write(buf, 2))
			errors++;
		if (bit5)
			it6112_fifo_status();
	}

	/* Stock sender end path: mdelay(10) before the final settle. */
	MDELAY(10);
	if (!bit5) {
		MDELAY(20);
		it6112_fifo_status();
	} else {
		it6112_update_bits(0x70, 0x04, 0x00);
		MDELAY(20);
	}
	LCM_LOGI("it6112: panel table done (%u ops, %u errors)\n",
		 (unsigned int)IT6112_PANEL_OP_N, errors);
}

/* Stock lcm_init_power writes 0x05=0xfe then 0x05=0x00 before the bias. */
static void it6112_power_on_write(void)
{
	unsigned char buf[2] = { 0x05, 0xfe };
	int ret;

	ret = it6112_write_retry(buf, 2, 3);
	LCM_LOGI("it6112: wake reg05=0xfe %s\n", ret ? "fail" : "ok");
	buf[1] = 0x00;
	ret = it6112_write_retry(buf, 2, 3);
	LCM_LOGI("it6112: wake reg05=0x00 %s\n", ret ? "fail" : "ok");
	MDELAY(2);
}

static int ocp2138_write(unsigned char reg, unsigned char val)
{
	struct mt_i2c_t i2c;
	unsigned char buf[2] = { reg, val };

	memset(&i2c, 0, sizeof(i2c));
	i2c.id = OCP2138_I2C_ID;
	i2c.addr = OCP2138_I2C_ADDR;
	i2c.mode = ST_MODE;
	i2c.speed = 100;
	return i2c_write(&i2c, buf, sizeof(buf)) == I2C_OK ? 0 : -1;
}

static int ocp2138_read(unsigned char reg, unsigned char *val)
{
	struct mt_i2c_t i2c;
	unsigned char buf[1] = { reg };

	memset(&i2c, 0, sizeof(i2c));
	i2c.id = OCP2138_I2C_ID;
	i2c.addr = OCP2138_I2C_ADDR;
	i2c.mode = ST_MODE;
	i2c.speed = 100;
	i2c.st_rs = I2C_TRANS_REPEATED_START;
	if (i2c_write_read(&i2c, buf, 1, 1) != I2C_OK)
		return -1;
	*val = buf[0];
	return 0;
}

/*
 * Stock LK sets the OCP2138/AW37503 bias to +/-5.8V before the panel reset:
 * selector 0x12 = 4.0V + 18 * 100mV in VPOS(0x00)/VNEG(0x01), then raises the
 * per-rail output GPIOs (outp = GPIO22, outn = GPIO21).  The stock order is
 * VPOS -> 5ms -> outp -> 10ms -> VNEG -> 10ms -> outn.
 */
static void lcm_bias_on(void)
{
	unsigned char id = 0;
	int ret;

	if (!ocp2138_read(0x04, &id))
		LCM_LOGI("ocp2138: chip id reg04=0x%02x%s\n", id,
			 id == 0x03 ? " (OCP2138)" : "");
	else
		LCM_LOGI("ocp2138: chip id read failed\n");

	ret = ocp2138_write(0x00, 0x12);
	LCM_LOGI("ocp2138: VPOS=+5.8V %s\n", ret ? "fail" : "ok");
	MDELAY(5);
	lcm_set_gpio_output(LCM_GPIO_OUTP, GPIO_OUT_ONE);
	MDELAY(10);
	ret = ocp2138_write(0x01, 0x12);
	LCM_LOGI("ocp2138: VNEG=-5.8V %s\n", ret ? "fail" : "ok");
	MDELAY(10);
	lcm_set_gpio_output(LCM_GPIO_OUTN, GPIO_OUT_ONE);
}

/*
 * Cold start, in the stock order: every rail off, then dvdd -> ext_pwr -> avdd
 * -> ts_rst (it6112_power_ldo_on), the IT6112 wake handshake, the +/-5.8V bias
 * and the TDDI reset pulse from stock lcm_init_power (5ms/5ms/165ms).
 */
static void lcm_power_on(void)
{
	LCM_LOGI("%s\n", __func__);
	lcm_set_gpio_output(LCM_GPIO_BL, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_OUTP, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_OUTN, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_TS_RST, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_RST, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_EXT_PWR, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_DVDD, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_AVDD, GPIO_OUT_ZERO);
	MDELAY(5);

	/* Stock it6112_power_ldo_on order: dvdd -> ext_pwr -> avdd. */
	lcm_set_gpio_output(LCM_GPIO_DVDD, GPIO_OUT_ONE);
	MDELAY(2);
	lcm_set_gpio_output(LCM_GPIO_EXT_PWR, GPIO_OUT_ONE);
	UDELAY(200);
	lcm_set_gpio_output(LCM_GPIO_AVDD, GPIO_OUT_ONE);
	MDELAY(5);

	lcm_set_gpio_output(LCM_GPIO_TS_RST, GPIO_OUT_ONE);
	MDELAY(2);
	it6112_power_on_write();

	lcm_bias_on();
	MDELAY(5);

	lcm_set_gpio_output(LCM_GPIO_RST, GPIO_OUT_ONE);
	MDELAY(5);
	lcm_set_gpio_output(LCM_GPIO_RST, GPIO_OUT_ZERO);
	MDELAY(5);
	lcm_set_gpio_output(LCM_GPIO_RST, GPIO_OUT_ONE);
	MDELAY(165);
}

static void lcm_power_off(void)
{
	LCM_LOGI("%s\n", __func__);
	lcm_set_gpio_output(LCM_GPIO_BL, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_OUTP, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_OUTN, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_TS_RST, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_RST, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_AVDD, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_EXT_PWR, GPIO_OUT_ZERO);
	lcm_set_gpio_output(LCM_GPIO_DVDD, GPIO_OUT_ZERO);
}

/*
 * Panel init table, identical to the stock kernel's (61 commands: panel and
 * touch config, sleep-out 0x11, display-on 0x29). Generated from the kernel
 * driver; do not edit by hand.
 */
static void __attribute__((unused)) lcm_initial_registers(void)
{
	unsigned int data_array[16];

/* tb8788p1: init table aligned 1:1 with the stock kernel
 * (extracted from the original kernel binary, 61 commands:
 * panel/touch config + sleep-out(0x11) + display-on(0x29)).
 * The previous LK-derived table sent 20 extra FF82/B0/FA page-0x82
 * writes after display-on that the stock kernel never sends and
 * which break the HX83102 TDDI touch scan. */
	data_array[0] = 0x043902;
	data_array[1] = 0x2E1083B9;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x053902;
	data_array[1] = 0xFF0C67D1;
	data_array[2] = 0x00000005;
	dsi_set_cmdq(data_array, 3, 1);

	data_array[0] = 0x123902;
	data_array[1] = 0xAFFA10B1;
	data_array[2] = 0xC12B2BAF;
	data_array[3] = 0x3636256B;
	data_array[4] = 0x21223636;
	data_array[5] = 0x00000015;
	dsi_set_cmdq(data_array, 6, 1);

	data_array[0] = 0x033902;
	data_array[1] = 0x002B2BD2;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x113902;
	data_array[1] = 0x684000B2;
	data_array[2] = 0x67220080;
	data_array[3] = 0x00000022;
	data_array[4] = 0xD7201500;
	data_array[5] = 0x00000000;
	dsi_set_cmdq(data_array, 6, 1);

	data_array[0] = 0x03BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x80B21502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x00BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x113902;
	data_array[1] = 0x886488B4;
	data_array[2] = 0x68648864;
	data_array[3] = 0x01800150;
	data_array[4] = 0x00FF0058;
	data_array[5] = 0x000000FF;
	dsi_set_cmdq(data_array, 6, 1);

	data_array[0] = 0xCDE91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x01BB1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x043902;
	data_array[1] = 0x8085FCBF;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x093902;
	data_array[1] = 0xA80370BA;
	data_array[2] = 0x8000F283;
	data_array[3] = 0x0000000D;
	dsi_set_cmdq(data_array, 4, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x000000D3;
	data_array[2] = 0x00040100;
	data_array[3] = 0x277F0010;
	data_array[4] = 0x16167F72;
	data_array[5] = 0x10320404;
	data_array[6] = 0x00160016;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD7E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x163902;
	data_array[1] = 0xA91832D3;
	data_array[2] = 0x1032A908;
	data_array[3] = 0x00100010;
	data_array[4] = 0x012B1B00;
	data_array[5] = 0x012C1C7F;
	data_array[6] = 0x00000F7F;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x183902;
	data_array[1] = 0x080200E0;
	data_array[2] = 0x2816110C;
	data_array[3] = 0x432C312C;
	data_array[4] = 0x5C5C4C48;
	data_array[5] = 0x9692786B;
	data_array[6] = 0x6663564C;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD8E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x183902;
	data_array[1] = 0x080200E0;
	data_array[2] = 0x2816110C;
	data_array[3] = 0x432C312C;
	data_array[4] = 0x5C5C4C48;
	data_array[5] = 0x9692786B;
	data_array[6] = 0x7263564C;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x01BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x053902;
	data_array[1] = 0x019B01B1;
	data_array[2] = 0x00000031;
	dsi_set_cmdq(data_array, 3, 1);

	data_array[0] = 0x0B3902;
	data_array[1] = 0x1236F4CB;
	data_array[2] = 0x6C28C016;
	data_array[3] = 0x00043F85;
	dsi_set_cmdq(data_array, 4, 1);

	data_array[0] = 0x0C3902;
	data_array[1] = 0x7C0001D3;
	data_array[2] = 0x10110000;
	data_array[3] = 0x01000A00;
	dsi_set_cmdq(data_array, 4, 1);

	data_array[0] = 0x02BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x073902;
	data_array[1] = 0x33004EB4;
	data_array[2] = 0x00883311;
	dsi_set_cmdq(data_array, 3, 1);

	data_array[0] = 0x043902;
	data_array[1] = 0x0200F2BF;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x00BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x0F3902;
	data_array[1] = 0x222323C0;
	data_array[2] = 0x0017A211;
	data_array[3] = 0x08000080;
	data_array[4] = 0x00636300;
	dsi_set_cmdq(data_array, 5, 1);

	data_array[0] = 0x093902;
	data_array[1] = 0x040400C8;
	data_array[2] = 0x13820000;
	data_array[3] = 0x000000FF;
	dsi_set_cmdq(data_array, 4, 1);

	data_array[0] = 0x043902;
	data_array[1] = 0x050407D0;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x251818D5;
	data_array[2] = 0x3A2E2D24;
	data_array[3] = 0x0908093A;
	data_array[4] = 0x01000108;
	data_array[5] = 0x0B0A0B00;
	data_array[6] = 0x0002030A;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD7E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x0D0203D5;
	data_array[2] = 0x050C0D0C;
	data_array[3] = 0x0F040504;
	data_array[4] = 0x070E0F0E;
	data_array[5] = 0x18060706;
	data_array[6] = 0x00202118;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x201818D6;
	data_array[2] = 0x2E3A3A21;
	data_array[3] = 0x0607062D;
	data_array[4] = 0x0E0F0E07;
	data_array[5] = 0x0405040F;
	data_array[6] = 0x000D0C05;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD7E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x020D0CD6;
	data_array[2] = 0x0A030203;
	data_array[3] = 0x000B0A0B;
	data_array[4] = 0x08010001;
	data_array[5] = 0x18090809;
	data_array[6] = 0x00252418;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0x021312E7;
	data_array[2] = 0x0E505002;
	data_array[3] = 0x282B1A0E;
	data_array[4] = 0x016B2C67;
	data_array[5] = 0x00000027;
	data_array[6] = 0x00001700;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0x01BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x083902;
	data_array[1] = 0x015002E7;
	data_array[2] = 0x0EF00DA0;
	dsi_set_cmdq(data_array, 3, 1);

	data_array[0] = 0x02BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0xFD01FAE7;
	data_array[2] = 0x27000001;
	data_array[3] = 0x00000000;
	data_array[4] = 0x00000000;
	data_array[5] = 0x00000000;
	data_array[6] = 0x00000000;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD7E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x073902;
	data_array[1] = 0x810000E7;
	data_array[2] = 0x00400200;
	dsi_set_cmdq(data_array, 3, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x00BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x02BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x0D3902;
	data_array[1] = 0xFFFFFFD8;
	data_array[2] = 0xFFF0FFFF;
	data_array[3] = 0xFFFFFFFF;
	data_array[4] = 0x000000F0;
	dsi_set_cmdq(data_array, 5, 1);

	data_array[0] = 0x03BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x173902;
	data_array[1] = 0xAAAAAAD8;
	data_array[2] = 0xAAAAAAAA;
	data_array[3] = 0xAAAAAAAA;
	data_array[4] = 0x555555AA;
	data_array[5] = 0x55555555;
	data_array[6] = 0x00555555;
	dsi_set_cmdq(data_array, 7, 1);

	data_array[0] = 0xD7E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x033902;
	data_array[1] = 0x005555D8;
	dsi_set_cmdq(data_array, 2, 1);

	data_array[0] = 0x00E91502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x00BD1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x02CC1502;
	dsi_set_cmdq(data_array, 1, 1);

	data_array[0] = 0x00110500;
	dsi_set_cmdq(data_array, 1, 1);
	MDELAY(120);

	data_array[0] = 0x00290500;
	dsi_set_cmdq(data_array, 1, 1);
	MDELAY(10);
}


static void lcm_set_util_funcs(const LCM_UTIL_FUNCS *util)
{
	memcpy(&lcm_util, util, sizeof(lcm_util));
}

static void lcm_get_params(LCM_PARAMS *params)
{
	memset(params, 0, sizeof(LCM_PARAMS));

	params->type = LCM_TYPE_DSI;
	params->width = FRAME_WIDTH;
	params->height = FRAME_HEIGHT;
	params->physical_width = 166;
	params->physical_height = 226;

	params->dsi.cont_clock = 1;
	params->dsi.ssc_disable = 1;
	params->dsi.mode = SYNC_PULSE_VDO_MODE;
	params->dsi.switch_mode = CMD_MODE;
	params->dsi.switch_mode_enable = 0;

	params->dsi.LANE_NUM = LCM_FOUR_LANE;
	params->dsi.data_format.color_order = LCM_COLOR_ORDER_RGB;
	params->dsi.data_format.trans_seq = LCM_DSI_TRANS_SEQ_MSB_FIRST;
	params->dsi.data_format.padding = LCM_DSI_PADDING_ON_LSB;
	params->dsi.data_format.format = LCM_DSI_FORMAT_RGB888;
	params->dsi.packet_size = 256;
	params->dsi.PS = LCM_PACKED_PS_24BIT_RGB888;

	params->dsi.vertical_sync_active = 8;
	params->dsi.vertical_backporch = 28;
	params->dsi.vertical_frontporch = 103;
	params->dsi.vertical_active_line = FRAME_HEIGHT;
	params->dsi.horizontal_sync_active = 14;
	params->dsi.horizontal_backporch = 28;
	params->dsi.horizontal_frontporch = 42;
	params->dsi.horizontal_active_pixel = FRAME_WIDTH;

	params->dsi.PLL_CLOCK = 746;
	params->dsi.CLK_HS_POST = 24;
	params->dsi.HS_PRPR = 7;
	params->dsi.clk_lp_per_line_enable = 0;
}

static void lcm_init(void)
{
	LCM_LOGI("%s\n", __func__);

	/*
	 * Mirror stock LK's lcm_init helper (0x5601eb48) step for step.
	 * The TDDI reset pulse is done in lcm_power_on(), before this sequence.
	 */
	it6112_id_check();
	DSI_clk_HS_mode(DISP_MODULE_DSI0, NULL, TRUE);
	MDELAY(5);
	it6112_aux_init();
	it6112_setup_bridge();
	it6112_aux_telemetry();
	it6112_aux_calib();
	it6112_update_bits(0x11, 0x80, 0x80);
	MDELAY(2);
	it6112_panel_send();
	MDELAY(10);
	it6112_update_bits(0x44, 0x01, 0x00);
	it6112_update_bits(0x11, 0x80, 0x00);
	MDELAY(2);
	it6112_write2(0x05, 0xfe);
	it6112_update_bits(0x06, 0x04, 0x04);
	it6112_write2(0x05, 0x00);
	it6112_link_check();

	lcm_set_gpio_output(LCM_GPIO_BL, GPIO_OUT_ONE);
	LCM_LOGI("%s done\n", __func__);
}

static void lcm_suspend(void)
{
	unsigned int data_array[16];

	LCM_LOGI("%s\n", __func__);
	data_array[0] = 0x00280500;
	dsi_set_cmdq(data_array, 1, 1);
	MDELAY(20);
	data_array[0] = 0x00100500;
	dsi_set_cmdq(data_array, 1, 1);
	MDELAY(120);
	lcm_power_off();
}

static void lcm_resume(void)
{
	lcm_power_on();
	lcm_init();
}

/* Himax IDs read back as 0x83, 0x11, 0x2B on this panel. */
static unsigned int lcm_compare_id(void)
{
	unsigned char id[3] = { 0 };
	unsigned int data_array[1];

	data_array[0] = 0x00033700; /* set max return size = 3 */
	dsi_set_cmdq(data_array, 1, 1);
	read_reg_v2(0x04, id, sizeof(id));
	LCM_LOGI("%s: id = 0x%02x,0x%02x,0x%02x\n", __func__, id[0], id[1], id[2]);
	return id[0] == 0x83;
}

static void lcm_setbacklight_cmdq(void *handle, unsigned int level)
{
	unsigned int data_array[16];

	/*
	 * The backlight is driven by the MT6370 BLED PWM; this only keeps the
	 * panel's own brightness register in step with the kernel driver.
	 * Packet layout follows the init table: long write, LSB-first params
	 * with the DCS command (0x51) first, then low byte, then high nibble.
	 */
	if (level > 255)
		level = 255;
	level = level * 4095 / 255;
	data_array[0] = 0x00033902;
	data_array[1] = ((level & 0xFF) << 16) | (((level >> 8) & 0xF) << 8) | 0x51;
	dsi_set_cmdq(data_array, 2, 1);
}

LCM_DRIVER hx83102p_2082110afh036002_53c_lcm_drv = {
	.name = "hx83102p_2082110afh036002_53c",
	.set_util_funcs = lcm_set_util_funcs,
	.get_params = lcm_get_params,
	.init = lcm_init,
	.suspend = lcm_suspend,
	.resume = lcm_resume,
	.init_power = lcm_power_on,
	.suspend_power = lcm_power_off,
	.resume_power = lcm_power_on,
	.compare_id = lcm_compare_id,
	.set_backlight_cmdq = lcm_setbacklight_cmdq,
};
