// SPDX-License-Identifier: GPL-2.0
/*
 * Touch input driver for the Jadard JD9365TX (HT05S-30MI-A1 panel)
 *
 * The JD9365TX is a TDDI chip: display and touch in one die. Its touch side
 * answers on I2C at 0x68 (see doc/Jadard_TP.md). On the cube's adapter board:
 *   - TP_SDA/TP_SCL reach the Pi's DSI connector I2C through a PCA9306;
 *   - TP_INT is not connected, so this driver polls;
 *   - TP_RESET is tied to the panel RESET, which the panel driver owns, so
 *     the touch chip is reset whenever the display is (re)initialised and is
 *     held in reset while the display is off. This driver never touches the
 *     reset line: it waits for the chip to answer, then initialises it, and
 *     starts over whenever a read fails.
 *
 * Register access goes through the chip's "backdoor": the unlock write
 * F2 AA 55 0F F0 68, then
 *   write: F2 <addr32 big-endian> <value>
 *   read:  F3 <addr32 big-endian> <len - 1>, repeated start, read len bytes
 * The read must be one combined transfer; with a STOP in between the chip
 * returns zeros. No wait is needed after the unlock (unlock_delay_ms). Reads
 * are at most read_chunk (16) bytes: longer ones come back garbled.
 *
 * Touch report: 53 bytes at 0x20011120 on the cube's panels (0x20021120 on
 * the JD9366TC, the same family; jadard,report-address overrides it).
 * Checked on the panels:
 *   byte 0         number of fingers down
 *   bytes 1..2     00 ff
 *   bytes 3 + 5*i  point i (0..9): x_hi x_lo y_hi y_lo w, in panel pixels
 *                  (e.g. 00 33 00 30 = 51, 48 near the top-left corner);
 *                  ff ff ff ff 01 when that slot is empty. w was 01 or 02
 *                  under a finger, maybe its size; unused here
 * Only the first 48 bytes (9 points) are read: three 16-byte reads. The 10th
 * point never came through right, though byte 0 counted 10 fingers.
 * Load with debug=1 to log every report that changes.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/unaligned.h>

#define JD_UNLOCK		{ 0xf2, 0xaa, 0x55, 0x0f, 0xf0, 0x68 }
#define JD_WRITE		0xf2
#define JD_READ			0xf3

#define JD_REG_CHIP_ID		0x40008076
/* 0x9032 per doc/Jadard_TP.md and the JD9366TC; the cube's panels answer 0x9084 */
static const u16 jd_chip_ids[] = { 0x9032, 0x9084 };
#define JD_REG_SOFT_RESET	0x40008004
#define JD_SOFT_RESET		0xa5
#define JD_REG_POR_INIT		0x40008081

#define JD_REPORT_ADDRESS	0x20011120
#define JD_MAX_POINTS		9	/* of the report's 10 */
#define JD_POINT_SIZE		5
#define JD_POINTS_OFFSET	3
#define JD_REPORT_LEN		(JD_POINTS_OFFSET + JD_MAX_POINTS * JD_POINT_SIZE)
#define JD_NO_TOUCH		100

/*
 * The Pi's kernel ticks every 4 ms (HZ=250), so the wait between polls is
 * 4, 8, ... ms; plus ~1 ms per read at 400 kHz, 4 ms gives ~200 polls a second
 * (8 would give ~105).
 */
#define JD_POLL_MS		4
/* How often to look for the chip while it isn't answering */
#define JD_RETRY_MS		500

static bool debug;
module_param(debug, bool, 0644);
MODULE_PARM_DESC(debug, "Log every touch report that changes");

static uint unlock_delay_ms;
module_param(unlock_delay_ms, uint, 0644);
MODULE_PARM_DESC(unlock_delay_ms, "Wait after the backdoor unlock before each access (ms)");

/*
 * Reads longer than this come back as their first byte repeated (found on the
 * Pi 5: 16 bytes work, 32 don't; i2ctransfer can read 53 at once). Likely the
 * pause while the I2C controller's FIFO is refilled mid-read.
 */
static uint read_chunk = 16;
module_param(read_chunk, uint, 0644);
MODULE_PARM_DESC(read_chunk, "Read the touch report this many bytes at a time");

/* Lets the report address be tried without rebuilding or reloading */
static uint report_address;
module_param(report_address, uint, 0644);
MODULE_PARM_DESC(report_address,
		 "Where to read touch reports (0: the device tree's, else 0x20011120)");

struct jd_touch {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties props;
	u32 report_address;
	bool ready;
	bool warned_id;
	unsigned long retry_at;		/* jiffies */
	u8 last[JD_REPORT_LEN];
	/* Transfer buffers, allocated apart from this struct so they're DMA-safe */
	u8 *cmd;
	u8 *rx;
};

static int jd_unlock(struct jd_touch *ts)
{
	static const u8 cmd[] = JD_UNLOCK;
	int ret;

	ret = i2c_master_send(ts->client, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	if (ret != sizeof(cmd))
		return -EIO;
	/* Not needed on the cube's panels; kept as a setting just in case */
	if (unlock_delay_ms)
		msleep(unlock_delay_ms);
	return 0;
}

static int jd_read(struct jd_touch *ts, u32 address, u8 *buf, u16 len)
{
	struct i2c_msg msgs[] = {
		{ .addr = ts->client->addr, .flags = I2C_M_DMA_SAFE,
		  .len = 6, .buf = ts->cmd },
		{ .addr = ts->client->addr, .flags = I2C_M_RD | I2C_M_DMA_SAFE,
		  .len = len, .buf = ts->rx },
	};
	int ret;

	if (len > JD_REPORT_LEN)
		return -EINVAL;

	ret = jd_unlock(ts);
	if (ret)
		return ret;

	ts->cmd[0] = JD_READ;
	put_unaligned_be32(address, &ts->cmd[1]);
	ts->cmd[5] = len - 1;
	memset(ts->rx, 0xee, len);	/* so bytes the chip never sent stand out */
	ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;
	memcpy(buf, ts->rx, len);
	return 0;
}

static bool jd_point_down(const u8 *report, int i)
{
	const u8 *p = &report[JD_POINTS_OFFSET + i * JD_POINT_SIZE];

	return p[0] <= JD_NO_TOUCH && p[2] <= JD_NO_TOUCH;
}

/*
 * Reads the touch report read_chunk bytes at a time, stopping once it has
 * every finger byte 0 counts (usually after the first piece: it holds the
 * first two). Points not read are left empty (ff).
 */
static int jd_read_report(struct jd_touch *ts, u8 *report)
{
	u16 chunk = clamp_t(uint, read_chunk, 1, JD_REPORT_LEN);
	u16 done, n;
	int i, found, ret;

	memset(report, 0xff, JD_REPORT_LEN);
	for (done = 0; done < JD_REPORT_LEN; done += n) {
		n = min_t(u16, chunk, JD_REPORT_LEN - done);
		ret = jd_read(ts, ts->report_address + done, report + done, n);
		if (ret)
			return ret;

		/* Fingers among the points read in full so far */
		found = 0;
		for (i = 0; i < JD_MAX_POINTS; i++) {
			if (JD_POINTS_OFFSET + (i + 1) * JD_POINT_SIZE > done + n)
				break;
			found += jd_point_down(report, i);
		}
		if (done + n > JD_POINTS_OFFSET && found >= report[0])
			break;
	}
	return 0;
}

static int jd_write(struct jd_touch *ts, u32 address, u8 value)
{
	u8 cmd[6] = { JD_WRITE };
	int ret;

	ret = jd_unlock(ts);
	if (ret)
		return ret;

	put_unaligned_be32(address, &cmd[1]);
	cmd[5] = value;
	ret = i2c_master_send(ts->client, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	return ret == sizeof(cmd) ? 0 : -EIO;
}

/* Checks the chip answers, then resets it so it reloads its touch settings */
static int jd_start(struct jd_touch *ts)
{
	struct device *dev = &ts->client->dev;
	u8 id[2];
	u16 chip;
	int i, ret;

	ret = jd_read(ts, JD_REG_CHIP_ID, id, sizeof(id));
	if (ret)
		return ret;
	chip = get_unaligned_le16(id);
	for (i = 0; i < ARRAY_SIZE(jd_chip_ids); i++)
		if (chip == jd_chip_ids[i])
			break;
	/*
	 * An unknown id still means a Jadard chip answered the backdoor, so
	 * carry on; say so once in case it's something else entirely.
	 */
	if (i == ARRAY_SIZE(jd_chip_ids) && !ts->warned_id) {
		dev_warn(dev, "unknown chip id %04x, trying anyway\n", chip);
		ts->warned_id = true;
	}

	/* Soft reset and POR init go together (doc/Jadard_TP.md) */
	ret = jd_write(ts, JD_REG_SOFT_RESET, JD_SOFT_RESET);
	if (ret)
		return ret;
	usleep_range(5000, 6000);
	ret = jd_write(ts, JD_REG_POR_INIT, 0x00);
	if (ret)
		return ret;
	msleep(100);

	memset(ts->last, 0, sizeof(ts->last));
	return 0;
}

static void jd_release_all(struct jd_touch *ts)
{
	int i;

	for (i = 0; i < JD_MAX_POINTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static void jd_poll(struct input_dev *input)
{
	struct jd_touch *ts = input_get_drvdata(input);
	struct device *dev = &ts->client->dev;
	u8 report[JD_REPORT_LEN];
	int i, ret;

	if (!ts->ready) {
		if (time_before(jiffies, ts->retry_at))
			return;
		ret = jd_start(ts);
		if (ret) {
			ts->retry_at = jiffies + msecs_to_jiffies(JD_RETRY_MS);
			return;
		}
		ts->ready = true;
		dev_info(dev, "touch controller ready, reading reports at %08x\n",
			 ts->report_address);
	}

	if (report_address && report_address != ts->report_address) {
		ts->report_address = report_address;
		memset(ts->last, 0, sizeof(ts->last));
		dev_info(dev, "reading reports at %08x\n", ts->report_address);
	}
	ret = jd_read_report(ts, report);
	if (ret) {
		/* Usually the panel driver holding the shared reset */
		dev_info(dev, "touch controller stopped answering (%d)\n", ret);
		ts->ready = false;
		ts->retry_at = jiffies + msecs_to_jiffies(JD_RETRY_MS);
		jd_release_all(ts);
		return;
	}

	if (!memcmp(report, ts->last, sizeof(report)))
		return;
	memcpy(ts->last, report, sizeof(report));

	if (debug)
		dev_info(dev, "report %*ph\n", (int)sizeof(report), report);

	for (i = 0; i < JD_MAX_POINTS; i++) {
		const u8 *p = &report[JD_POINTS_OFFSET + i * JD_POINT_SIZE];
		bool down = report[0] && jd_point_down(report, i);

		input_mt_slot(input, i);
		if (!input_mt_report_slot_state(input, MT_TOOL_FINGER, down))
			continue;
		touchscreen_report_pos(input, &ts->props,
				       p[0] << 8 | p[1], p[2] << 8 | p[3],
				       true);
	}
	input_mt_sync_frame(input);
	input_sync(input);
}

static int jd_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct jd_touch *ts;
	struct input_dev *input;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -ENXIO,
				     "I2C adapter can't do combined transfers\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->cmd = devm_kzalloc(dev, 6, GFP_KERNEL);
	ts->rx = devm_kzalloc(dev, JD_REPORT_LEN, GFP_KERNEL);
	if (!ts->cmd || !ts->rx)
		return -ENOMEM;
	ts->client = client;
	ts->report_address = JD_REPORT_ADDRESS;
	of_property_read_u32(dev->of_node, "jadard,report-address",
			     &ts->report_address);
	/* Look for the chip on the first poll */
	ts->retry_at = jiffies;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->input = input;
	input->name = "JD9365TX touchscreen";
	input->id.bustype = BUS_I2C;
	input_set_drvdata(input, ts);

	/* Panel-native 720 x 720 unless the DT says otherwise */
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 719, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 719, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);

	ret = input_mt_init_slots(input, JD_MAX_POINTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_setup_polling(input, jd_poll);
	if (ret)
		return ret;
	input_set_poll_interval(input, JD_POLL_MS);
	/* Slower polling can be set in /sys/class/input/eventN/device/poll */
	input_set_max_poll_interval(input, 2000);

	/*
	 * The chip may not answer yet: the panel driver holds it in reset
	 * until the display is brought up. jd_poll() keeps looking for it.
	 */
	ret = input_register_device(input);
	if (ret)
		return ret;

	i2c_set_clientdata(client, ts);
	return 0;
}

static const struct of_device_id jd_of_match[] = {
	{ .compatible = "jadard,jd9365tx-touch" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, jd_of_match);

static const struct i2c_device_id jd_id[] = {
	{ "jd9365tx-touch" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, jd_id);

static struct i2c_driver jd_driver = {
	.probe = jd_probe,
	.id_table = jd_id,
	.driver = {
		.name = "touch-jadard-jd9365tx",
		.of_match_table = jd_of_match,
	},
};
module_i2c_driver(jd_driver);

MODULE_AUTHOR("ShiCheng Lu");
MODULE_DESCRIPTION("Jadard JD9365TX touch input driver (polled)");
MODULE_LICENSE("GPL");
