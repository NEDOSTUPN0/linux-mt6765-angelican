// SPDX-License-Identifier: GPL-2.0-only
/* Himax HX83102D SPI touchscreen with volatile firmware */

#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <drm/drm_panel.h>

#define HX_ID			0x900000d0
#define HX_STATE		0x900000a8
#define HX_FW_CTRL		0x9000005c
#define HX_RELOAD		0x90000048
#define HX_RESET		0x90000018
#define HX_FLASH_RELOAD		0x10007f00
#define HX_FW_STATUS		0x100072c0
#define HX_OVERLAY_REPLY	0x10007ffc
#define HX_CRC_STATUS		0x80050000
#define HX_CRC_RESULT		0x80050018
#define HX_CRC_START		0x80050020
#define HX_CRC_COMMAND		0x80050028
#define HX_ISRAM		0x20000000
#define HX_DSRAM		0x10000000
#define HX_CHUNK		512
#define HX_POINTS		10

struct hx83102d {
	struct spi_device *spi;
	struct input_dev *input;
	struct touchscreen_properties props;
	struct gpio_desc *reset;
	struct drm_panel_follower follower;
	struct work_struct boot;
	const char *fw_name;
	bool running;
	u8 *tx;
};

static int hx_read(struct hx83102d *ts, u8 reg, void *data, size_t len)
{
	u8 cmd[] = { 0xf3, reg, 0 };

	return spi_write_then_read(ts->spi, cmd, sizeof(cmd), data, len);
}

/* The boot worker owns the transfer buffer until it enables the IRQ. */
static int hx_write(struct hx83102d *ts, u8 reg, u8 value)
{
	ts->tx[0] = 0xf2;
	ts->tx[1] = reg;
	ts->tx[2] = value;
	return spi_write(ts->spi, ts->tx, 3);
}

static int hx_burst(struct hx83102d *ts, bool increment)
{
	int ret;

	ret = hx_write(ts, 0x13, 0x31);
	if (ret)
		return ret;
	return hx_write(ts, 0x0d, 0x10 | increment);
}

static int hx_ahb_write(struct hx83102d *ts, u32 addr, const void *data, size_t len)
{
	ts->tx[0] = 0xf2;
	ts->tx[1] = 0;
	put_unaligned_le32(addr, ts->tx + 2);
	if (len)
		memcpy(ts->tx + 6, data, len);
	return spi_write(ts->spi, ts->tx, 6 + len);
}

static int hx_write32(struct hx83102d *ts, u32 addr, u32 value)
{
	__le32 data = cpu_to_le32(value);

	return hx_ahb_write(ts, addr, &data, sizeof(data));
}

static int hx_read32(struct hx83102d *ts, u32 addr, u32 *value)
{
	__le32 data;
	int ret;

	ret = hx_ahb_write(ts, addr, NULL, 0);
	if (ret)
		return ret;
	ret = hx_write(ts, 0x0c, 0);
	if (ret)
		return ret;
	ret = hx_read(ts, 0x08, &data, sizeof(data));
	if (!ret)
		*value = le32_to_cpu(data);
	return ret;
}

static void hx_reset(struct hx83102d *ts)
{
	gpiod_set_value_cansleep(ts->reset, 1);
	msleep(20);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(20);
}

static int hx_enter_safe_mode(struct hx83102d *ts)
{
	u32 val;
	int ret, i;

	hx_reset(ts);
	ret = hx_burst(ts, false);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_RESET, 0x55);
	if (ret)
		return ret;
	usleep_range(10000, 11000);
	ret = hx_burst(ts, false);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_FW_CTRL, 0xa5);
	if (ret)
		return ret;
	usleep_range(10000, 11000);

	for (i = 0; i < 10; i++) {
		ret = hx_write(ts, 0x31, 0x27);
		if (ret)
			return ret;
		ret = hx_write(ts, 0x32, 0x95);
		if (ret)
			return ret;
		ret = hx_read32(ts, HX_STATE, &val);
		if (ret)
			return ret;
		if ((val & 0xff) == 0x0c)
			break;
		usleep_range(5000, 6000);
	}
	if (i == 10) {
		dev_err(&ts->spi->dev, "Safe mode timeout, state %#x\n", val);
		return -ETIMEDOUT;
	}

	ret = hx_read32(ts, HX_ID, &val);
	if (ret)
		return ret;
	if (val >> 8 != 0x83102d) {
		dev_err(&ts->spi->dev, "Unexpected ID %#x\n", val);
		return -ENODEV;
	}
	dev_dbg(&ts->spi->dev, "Controller ID %#x\n", val);

	/* Reset the timing controller and pulse ADC reset. */
	ret = hx_write32(ts, 0x80020020, 0);
	if (ret)
		return ret;
	usleep_range(1000, 1500);
	ret = hx_write32(ts, 0x80020094, 0);
	if (ret)
		return ret;
	usleep_range(1000, 1500);
	ret = hx_write32(ts, 0x80020094, 1);
	if (ret)
		return ret;
	/* Select coordinate output and clear factory sorting mode. */
	ret = hx_write32(ts, 0x800204f4, 0);
	if (ret)
		return ret;
	return hx_write32(ts, 0x10007f04, 0);
}

static int hx_upload(struct hx83102d *ts, u32 addr, const u8 *data, u32 len, u32 crc)
{
	u32 offset, val;
	int ret, err;

	ret = hx_burst(ts, true);
	if (ret)
		return ret;
	for (offset = 0; offset < len; offset += HX_CHUNK) {
		ret = hx_ahb_write(ts, addr + offset, data + offset,
				   min_t(u32, HX_CHUNK, len - offset));
		if (ret)
			return ret;
	}
	ret = hx_burst(ts, false);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_CRC_START, addr);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_CRC_COMMAND, 0x990000 | (len / 4));
	if (ret)
		return ret;
	ret = read_poll_timeout(hx_read32, err, err || !(val & 1), 1000, 100000,
				false, ts, HX_CRC_STATUS, &val);
	if (ret || err)
		return err ?: ret;
	ret = hx_read32(ts, HX_CRC_RESULT, &val);
	if (ret)
		return ret;
	if (val != crc) {
		dev_err(&ts->spi->dev, "SRAM %#x CRC %#x, expected %#x\n", addr, val, crc);
		return -EBADMSG;
	}
	return 0;
}

static int hx_load_64k(struct hx83102d *ts, const u8 *data)
{
	/* Legacy images have an embedded CRC in each fixed-size section. */
	static const struct {
		u32 addr, offset, size;
	} sections[] = {
		{ HX_ISRAM,   0x0000, 0xc000 },
		{ 0x10007000, 0xc000, 128 },
		{ 0x10007084, 0xc0fe, 528 },
		{ 0x10007300, 0xca00, 128 },
		{ 0x10007b00, 0xd640, 1200 },
		{ 0x10006a00, 0xd320, 800 },
		{ 0x10007500, 0xe000, 1536 },
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(sections); i++) {
		ret = hx_upload(ts, sections[i].addr, data + sections[i].offset,
				sections[i].size, 0);
		if (ret)
			return ret;
	}
	return 0;
}

static u32 hx_table_offset(const u8 *data)
{
	int i, j;

	/* Newer images can relocate the table using a checksummed descriptor. */
	if (!get_unaligned_le64(data) && data[14] == 0x87) {
		for (i = 0; i < SZ_1K; i += 16) {
			u8 sum = 0;

			if (!memchr_inv(data + i, 0, 16))
				break;
			for (j = 0; j < 16; j++)
				sum += data[i + j];
			if (!sum && get_unaligned_le32(data + i) == 0x0a)
				return get_unaligned_le32(data + i + 4);
		}
	}
	return SZ_64K;
}

struct hx_section {
	u32 addr, size;
	const u8 *data;
};

static int hx_load_partitions(struct hx83102d *ts, const struct firmware *fw)
{
	struct hx_section code = {}, border = {};
	u32 table = hx_table_offset(fw->data);
	u32 lo = SZ_32K, hi = 0, cfg_len;
	unsigned int count, i, overlay = 0;
	const u8 *p;
	int ret;

	if (table > fw->size - 16)
		return -EINVAL;
	p = fw->data + table;
	count = p[12];
	if (count < 2 || count > (fw->size - table) / 16)
		return -EINVAL;

	/* Configuration CRC covers the gaps between DSRAM sections too. */
	u8 *cfg __free(kfree) = kzalloc(SZ_32K, GFP_KERNEL);
	if (!cfg)
		return -ENOMEM;

	for (i = 0; i < count; i++, p += 16) {
		u32 addr = get_unaligned_le32(p);
		u32 size = get_unaligned_le32(p + 4);
		u32 off = get_unaligned_le32(p + 8);
		struct hx_section *section;

		if (!i) {
			section = &code;
		} else if (get_unaligned_le16(p + 14) == 0x5566) {
			/* Overlay 2 is normal touch; skip sorting and gestures. */
			if (p[13] != 2)
				continue;
			section = &border;
		} else if (addr == 0x20008ce0) {
			/* Older tables identify overlays only by their order. */
			if (overlay++ != 2)
				continue;
			section = &border;
		} else {
			section = NULL;
		}

		if (!size || off > fw->size || size > fw->size - off)
			return -EINVAL;
		if (section) {
			if (section->data || addr < HX_ISRAM || addr >= HX_ISRAM + SZ_64K ||
			    size > HX_ISRAM + SZ_64K - addr || !IS_ALIGNED(addr | size, 4))
				return -EINVAL;
			section->addr = addr;
			section->size = size;
			section->data = fw->data + off;
		} else {
			addr = round_down(addr, 4) - HX_DSRAM;
			if (addr >= SZ_32K || size > SZ_32K - addr)
				return -EINVAL;
			memcpy(cfg + addr, fw->data + off, size);
			lo = min(lo, addr);
			hi = max(hi, addr + size);
		}
	}
	if (lo >= hi || ALIGN(hi - lo, 16) > SZ_32K - lo)
		return -EINVAL;

	ret = hx_upload(ts, code.addr, code.data, code.size, 0);
	if (ret)
		return ret;
	cfg_len = ALIGN(hi - lo, 16);
	ret = hx_upload(ts, HX_DSRAM + lo, cfg + lo, cfg_len, crc32c(~0, cfg + lo, cfg_len));
	if (ret || !border.data)
		return ret;
	ret = hx_upload(ts, border.addr, border.data, border.size, 0);
	if (ret)
		return ret;
	return hx_write32(ts, HX_OVERLAY_REPLY, 0x66);
}

static int hx_start(struct hx83102d *ts)
{
	u32 val;
	int i, ret;

	ret = hx_write32(ts, 0x10007294, 1);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_FLASH_RELOAD, 0x9aa9);
	if (ret)
		return ret;
	ret = hx_write32(ts, HX_FW_CTRL, 0);
	if (ret)
		return ret;
	usleep_range(10000, 11000);
	hx_reset(ts);
	ret = hx_burst(ts, false);
	if (ret)
		return ret;
	for (i = 0; i < 20; i++) {
		ret = hx_write32(ts, HX_RELOAD, 0xec);
		if (ret)
			return ret;
		usleep_range(1000, 1500);
		ret = hx_read32(ts, HX_RELOAD, &val);
		if (ret)
			return ret;
		if ((val & 0xffff) == 0x1ec)
			break;
	}
	if (i == 20)
		return -ETIMEDOUT;

	for (i = 0; i < 100; i++) {
		ret = hx_read32(ts, HX_FLASH_RELOAD, &val);
		if (ret || val >> 16 == 0xa99a)
			return ret;
		ret = hx_read32(ts, HX_FW_STATUS, &val);
		if (ret || (val & 0xffff) == 0x72c0)
			return ret;
		usleep_range(5000, 6000);
	}
	return -ETIMEDOUT;
}

static void hx_boot(struct work_struct *work)
{
	struct hx83102d *ts = container_of(work, struct hx83102d, boot);
	struct device *dev = &ts->spi->dev;
	const struct firmware *fw;
	int ret;

	ret = request_firmware_direct(&fw, ts->fw_name, dev);
	if (ret) {
		dev_err(dev, "Cannot load %s: %d\n", ts->fw_name, ret);
		return;
	}
	if (fw->size < SZ_64K) {
		ret = -EINVAL;
		goto out;
	}
	ret = hx_enter_safe_mode(ts);
	if (ret)
		goto out;
	if (fw->size == SZ_64K)
		ret = hx_load_64k(ts, fw->data);
	else
		ret = hx_load_partitions(ts, fw);
	if (ret)
		goto out;
	ret = hx_start(ts);
	if (!ret) {
		dev_info_once(dev, "HX83102D firmware running (%zu bytes)\n", fw->size);
		ts->running = true;
		enable_irq(ts->spi->irq);
	}
out:
	if (ret)
		dev_err(dev, "Failed to boot %s (%zu bytes): %d\n", ts->fw_name, fw->size, ret);
	release_firmware(fw);
}

static irqreturn_t hx_irq(int irq, void *data)
{
	struct hx83102d *ts = data;
	u8 buf[56], sum = 0;
	int i, points, ret, err;

	ret = hx_write(ts, 0x11, 0);
	if (ret)
		goto fail;
	ret = hx_read(ts, 0x30, buf, sizeof(buf));
	err = hx_write(ts, 0x11, 1);
	if (ret || err)
		goto fail;
	for (i = 0; i < sizeof(buf); i++)
		sum += buf[i];
	points = buf[52] == 0xff ? 0 : buf[52] & 0xf;
	if (sum || points > HX_POINTS || !memchr_inv(buf, 0, sizeof(buf)))
		goto fail;

	for (i = 0; i < HX_POINTS && points; i++) {
		u16 x = get_unaligned_be16(buf + i * 4);
		u16 y = get_unaligned_be16(buf + i * 4 + 2);

		if (x > ts->props.max_x || y > ts->props.max_y)
			continue;
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->props, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, buf[40 + i]);
		points--;
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;

fail:
	dev_warn_ratelimited(&ts->spi->dev, "Invalid touch report\n");
	return IRQ_HANDLED;
}

static int hx_panel_enabled(struct drm_panel_follower *follower)
{
	struct hx83102d *ts = container_of(follower, struct hx83102d, follower);

	schedule_work(&ts->boot);
	return 0;
}

static int hx_panel_disabling(struct drm_panel_follower *follower)
{
	struct hx83102d *ts = container_of(follower, struct hx83102d, follower);

	cancel_work_sync(&ts->boot);
	if (ts->running) {
		disable_irq(ts->spi->irq);
		ts->running = false;
		input_mt_sync_frame(ts->input);
		input_sync(ts->input);
	}
	return 0;
}

static const struct drm_panel_follower_funcs hx_panel_ops = {
	.panel_enabled = hx_panel_enabled,
	.panel_disabling = hx_panel_disabling,
};

static int hx_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct hx83102d *ts;
	struct input_dev *input;
	int ret;

	if (spi->irq <= 0)
		return -EINVAL;
	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->spi = spi;
	ts->tx = devm_kmalloc(dev, HX_CHUNK + 6, GFP_KERNEL);
	if (!ts->tx)
		return -ENOMEM;
	ret = device_property_read_string(dev, "firmware-name", &ts->fw_name);
	if (ret)
		return dev_err_probe(dev, ret, "Missing firmware name\n");
	ret = devm_regulator_get_enable_optional(dev, "vcc");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "Cannot enable VCC\n");
	if (!ret)
		msleep(100);
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "Cannot get touch reset\n");

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->input = input;
	input->name = "Himax HX83102D";
	input->id.bustype = BUS_SPI;
	input_set_capability(input, EV_ABS, ABS_MT_POSITION_X);
	input_set_capability(input, EV_ABS, ABS_MT_POSITION_Y);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);
	if (!ts->props.max_x || !ts->props.max_y)
		return -EINVAL;
	ret = input_mt_init_slots(input, HX_POINTS, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, spi->irq, NULL, hx_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN, dev_name(dev), ts);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot request touch IRQ\n");

	INIT_WORK(&ts->boot, hx_boot);
	ts->follower.funcs = &hx_panel_ops;
	return devm_drm_panel_add_follower(dev, &ts->follower);
}

static const struct of_device_id hx_of_match[] = {
	{ .compatible = "himax,hx83102d" },
	{}
};
MODULE_DEVICE_TABLE(of, hx_of_match);

static const struct spi_device_id hx_spi_ids[] = {
	{ "hx83102d" },
	{}
};
MODULE_DEVICE_TABLE(spi, hx_spi_ids);

static struct spi_driver hx_driver = {
	.driver = {
		.name = "himax-hx83102d",
		.of_match_table = hx_of_match,
	},
	.probe = hx_probe,
	.id_table = hx_spi_ids,
};
module_spi_driver(hx_driver);

MODULE_DESCRIPTION("Himax HX83102D SPI touchscreen");
MODULE_LICENSE("GPL");
