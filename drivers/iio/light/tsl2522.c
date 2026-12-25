// SPDX-License-Identifier: GPL-2.0-only
/*
 * ams OSRAM TSL2522 ambient light sensor
 *
 * Two modulators measure the four photopic and the two infrared photodiodes at
 * the same time. The chip sets the gain itself: before each measurement it
 * predicts one from a short sample, over a range of 1:4096. The driver polls;
 * the interrupt, the FIFO and the flicker engine are not used.
 *
 * Datasheet DS001058:
 * https://ams-osram.com/products/sensor-solutions/ambient-light-color-spectral-proximity-sensors/ams-tsl2522-ambient-light-sensor-with-flicker-detection
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>

#define TSL2522_REG_ENABLE		0x80
#define TSL2522_ENABLE_PON		BIT(0)
#define TSL2522_ENABLE_AEN		BIT(1)
#define TSL2522_REG_SAMPLE_TIME0	0x83
#define TSL2522_REG_SAMPLE_TIME1	0x84
#define TSL2522_REG_ALS_NR_SAMPLES0	0x85
#define TSL2522_REG_ALS_NR_SAMPLES1	0x86
#define TSL2522_REG_ID			0x92
#define TSL2522_ID			0x5c
#define TSL2522_REG_ALS_STATUS		0x94
#define TSL2522_ALS_DATA0_SATURATED	BIT(5)
#define TSL2522_ALS_DATA1_SATURATED	BIT(4)
#define TSL2522_ALS_DATA0_SCALED	BIT(2)
#define TSL2522_ALS_DATA1_SCALED	BIT(1)
#define TSL2522_REG_STATUS2		0x9d
#define TSL2522_STATUS2_ALS_VALID	BIT(6)
#define TSL2522_REG_AGC_NR_SAMPLES0	0xac
#define TSL2522_REG_CONTROL		0xb1
#define TSL2522_CONTROL_SOFT_RESET	BIT(3)
#define TSL2522_REG_SEQR_FD_0		0xcf
#define TSL2522_REG_STEP0_SMUX_L	0xdc
#define TSL2522_REG_STEP0_SMUX_H	0xdd
#define TSL2522_REG_AGC_ASAT_STEP1_SMUX_H	0xdf
#define TSL2522_REG_AGC_PREDICT_STEP2_SMUX_H	0xe1
#define TSL2522_REG_CALIB_CFG0		0xe4
#define TSL2522_REG_CALIB_CFG2		0xe6
#define TSL2522_REG_FIFO_DATA_CFG0	0xf9
#define TSL2522_REG_FIFO_DATA_CFG1	0xfa

/* ALS data is 0xfffe when the counter overflowed, 0xffff when the input did */
#define TSL2522_DATA_OVERFLOW		0xfffe
/* Data without its "scaled" status bit counts in steps of 2^ALS_SCALE */
#define TSL2522_ALS_SCALE		4

/* 400 samples of 180 cycles of the 720 kHz clock */
#define TSL2522_INTEGRATION_MS		100
#define TSL2522_POLL_US			(10 * USEC_PER_MSEC)
#define TSL2522_TIMEOUT_US		(500 * USEC_PER_MSEC)
/* A running chip has new data long before this, a stopped one never */
#define TSL2522_STALE_MS		1000
/* The gain catches up with a sudden light within a measurement or two */
#define TSL2522_MAX_SATURATED		3
#define TSL2522_AUTOSUSPEND_MS		2000

#define TSL2522_MAX_LUX_ENTRIES		4
#define TSL2522_MAX_LUX_SCALE		100000
#define TSL2522_MAX_LUX_MICRO		(1000000ULL * MICRO)
#define TSL2522_MAX_CALIBSCALE		10

/* Typical gains in thousandths, from the ratios to 128x in the datasheet */
static const u32 tsl2522_gains[] = {
	514, 1034, 2033, 4035, 8242, 16060, 32080, 63682, 128000, 247040,
	486400, 949760, 1799680, 3244800,
};

/**
 * struct tsl2522_lux - how counts become lux in one kind of light
 * @max_ratio: applies up to this ratio of infrared to photopic counts, 1e-3
 * @photopic: weight of the photopic counts, 1e-6
 * @infrared: weight of the infrared counts taken off them, 1e-6
 * @scale: lux of one weighted count per ms at gain 1
 */
struct tsl2522_lux {
	u32 max_ratio;
	u32 photopic;
	u32 infrared;
	u32 scale;
};

enum { TSL2522_PHOTOPIC, TSL2522_INFRARED, TSL2522_NUM_MODULATORS };

struct tsl2522_sample {
	u32 count[TSL2522_NUM_MODULATORS];
	u32 gain[TSL2522_NUM_MODULATORS];
};

struct tsl2522_data {
	struct regmap *regmap;
	/* Protects the sample and its bookkeeping */
	struct mutex lock;
	struct tsl2522_sample sample;
	unsigned long sample_time;
	bool sample_valid;
	unsigned int saturated;
	u32 calibscale;
	unsigned int num_lux;
	struct tsl2522_lux lux[TSL2522_MAX_LUX_ENTRIES];
};

/* What differs from the values after a reset */
static const struct reg_sequence tsl2522_config[] = {
	/* 250 us a sample (the reset value), 400 samples: 100 ms */
	{ TSL2522_REG_ALS_NR_SAMPLES0, (400 - 1) & 0xff },
	{ TSL2522_REG_ALS_NR_SAMPLES1, (400 - 1) >> 8 },
	/* 20 samples to predict the gain from: 5 ms */
	{ TSL2522_REG_AGC_NR_SAMPLES0, 20 - 1 },
	/* Photodiodes 1 to 4 (photopic) on modulator 0, 0 and 5 (IR) on 1 */
	{ TSL2522_REG_STEP0_SMUX_L, 0x56 },
	{ TSL2522_REG_STEP0_SMUX_H, 0x09 },
	/* The gain follows the prediction alone, not single saturated samples */
	{ TSL2522_REG_AGC_ASAT_STEP1_SMUX_H, 0x03 },
	{ TSL2522_REG_AGC_PREDICT_STEP2_SMUX_H, 0xf8 },
	/* Auto-zero, gain prediction and residuals before each measurement */
	{ TSL2522_REG_CALIB_CFG0, 0x01 },
	{ TSL2522_REG_CALIB_CFG2, 0xf3 },
	/* Keep flicker off the step the light is measured in, FIFO unused */
	{ TSL2522_REG_SEQR_FD_0, 0x02 },
	{ TSL2522_REG_FIFO_DATA_CFG0, 0x0f },
	{ TSL2522_REG_FIFO_DATA_CFG1, 0x0f },
};

static const struct regmap_config tsl2522_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static int tsl2522_start(struct tsl2522_data *data)
{
	int ret;

	data->sample_valid = false;
	data->saturated = 0;

	ret = regmap_write(data->regmap, TSL2522_REG_ENABLE, TSL2522_ENABLE_PON);
	if (ret)
		return ret;

	/* The oscillator starts before the first measurement */
	fsleep(10 * USEC_PER_MSEC);

	return regmap_write(data->regmap, TSL2522_REG_ENABLE,
			    TSL2522_ENABLE_PON | TSL2522_ENABLE_AEN);
}

static int tsl2522_stop(struct tsl2522_data *data)
{
	return regmap_write(data->regmap, TSL2522_REG_ENABLE, 0);
}

/* Reads the measurement that is ready. 1 if it was saturated. */
static int tsl2522_fetch(struct tsl2522_data *data)
{
	static const u8 saturated[] = {
		TSL2522_ALS_DATA0_SATURATED, TSL2522_ALS_DATA1_SATURATED,
	};
	static const u8 scaled[] = {
		TSL2522_ALS_DATA0_SCALED, TSL2522_ALS_DATA1_SCALED,
	};
	struct tsl2522_sample sample;
	bool overflow = false;
	u8 buf[8];
	int ret;

	/*
	 * ALS_STATUS latches the data that follows it: two counts, two unused
	 * bytes and ALS_STATUS2 with the gains.
	 */
	ret = regmap_bulk_read(data->regmap, TSL2522_REG_ALS_STATUS, buf, sizeof(buf));
	if (ret)
		return ret;

	for (unsigned int i = 0; i < TSL2522_NUM_MODULATORS; i++) {
		unsigned int gain = i ? FIELD_GET(GENMASK(7, 4), buf[7]) :
					FIELD_GET(GENMASK(3, 0), buf[7]);
		u32 count = buf[1 + 2 * i] | buf[2 + 2 * i] << 8;

		if (gain >= ARRAY_SIZE(tsl2522_gains))
			return -EIO;
		if ((buf[0] & saturated[i]) || count >= TSL2522_DATA_OVERFLOW)
			overflow = true;
		if (!(buf[0] & scaled[i]))
			count <<= TSL2522_ALS_SCALE;

		sample.count[i] = count;
		sample.gain[i] = tsl2522_gains[gain];
	}

	/*
	 * A saturated count says nothing but "more than this", and the next
	 * measurement has a lower gain. Take it only if that does not help.
	 */
	if (overflow && ++data->saturated < TSL2522_MAX_SATURATED)
		return 1;

	data->saturated = overflow ? TSL2522_MAX_SATURATED : 0;
	data->sample = sample;
	data->sample_time = jiffies;
	data->sample_valid = true;

	return 0;
}

/*
 * Brings data->sample up to date. Waits only for the first measurement after
 * a start: later on, the last one stands until the chip has a newer one, so
 * that a reader that polls several sensors in turn is not held up.
 */
static int tsl2522_measure(struct tsl2522_data *data)
{
	unsigned int status;
	int ret;

	if (data->sample_valid) {
		ret = regmap_read(data->regmap, TSL2522_REG_STATUS2, &status);
		if (ret)
			return ret;
		if (status & TSL2522_STATUS2_ALS_VALID) {
			ret = tsl2522_fetch(data);
			return min(ret, 0);
		}
		if (time_before(jiffies, data->sample_time +
				msecs_to_jiffies(TSL2522_STALE_MS)))
			return 0;

		/* A sequencer error switches the measurement off by itself */
		ret = tsl2522_stop(data);
		if (!ret)
			ret = tsl2522_start(data);
		if (ret)
			return ret;
	}

	do {
		ret = regmap_read_poll_timeout(data->regmap, TSL2522_REG_STATUS2,
					       status,
					       status & TSL2522_STATUS2_ALS_VALID,
					       TSL2522_POLL_US, TSL2522_TIMEOUT_US);
		if (!ret)
			ret = tsl2522_fetch(data);
	} while (ret > 0);

	/* Nothing measured since the start: begin again for the next reader */
	if (ret == -ETIMEDOUT && !tsl2522_stop(data))
		tsl2522_start(data);

	return ret;
}

static u64 tsl2522_lux_micro(const struct tsl2522_data *data)
{
	const struct tsl2522_sample *s = &data->sample;
	const struct tsl2522_lux *lux = data->lux;
	u64 photopic = s->count[TSL2522_PHOTOPIC];
	u64 infrared, ratio, weighted, micro;
	unsigned int i;

	if (!photopic)
		return 0;

	/* Both counts at the photopic channel's gain */
	infrared = div_u64((u64)s->count[TSL2522_INFRARED] * s->gain[TSL2522_PHOTOPIC],
			   s->gain[TSL2522_INFRARED]);
	ratio = div64_u64(infrared * MILLI, photopic);
	for (i = 0; i < data->num_lux - 1; i++)
		if (ratio <= lux[i].max_ratio)
			break;

	weighted = photopic * lux[i].photopic;
	if (weighted <= infrared * lux[i].infrared)
		return 0;
	weighted -= infrared * lux[i].infrared;

	/* Weights of 1e-6 give microlux, the gain is in thousandths */
	micro = div_u64(weighted * lux[i].scale * (MILLI / TSL2522_INTEGRATION_MS),
			s->gain[TSL2522_PHOTOPIC]);
	micro = min(micro, TSL2522_MAX_LUX_MICRO);

	return div_u64(micro * data->calibscale, MICRO);
}

static int tsl2522_read_sample(struct tsl2522_data *data,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct device *dev = regmap_get_device(data->regmap);
	u32 rem;
	int ret;

	PM_RUNTIME_ACQUIRE_AUTOSUSPEND(dev, pm);
	ret = PM_RUNTIME_ACQUIRE_ERR(&pm);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);

	ret = tsl2522_measure(data);
	if (ret)
		return ret;

	switch (mask) {
	case IIO_CHAN_INFO_PROCESSED:
		*val = div_u64_rem(tsl2522_lux_micro(data), MICRO, &rem);
		*val2 = rem;
		return IIO_VAL_INT_PLUS_MICRO;
	case IIO_CHAN_INFO_RAW:
		*val = data->sample.count[chan->address];
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_HARDWAREGAIN:
		*val = data->sample.gain[chan->address] / MILLI;
		*val2 = data->sample.gain[chan->address] % MILLI * MILLI;
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
}

static int tsl2522_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct tsl2522_data *data = iio_priv(indio_dev);

	if (mask == IIO_CHAN_INFO_CALIBSCALE) {
		guard(mutex)(&data->lock);
		*val = data->calibscale / MICRO;
		*val2 = data->calibscale % MICRO;
		return IIO_VAL_INT_PLUS_MICRO;
	}

	return tsl2522_read_sample(data, chan, val, val2, mask);
}

static int tsl2522_write_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int val, int val2, long mask)
{
	struct tsl2522_data *data = iio_priv(indio_dev);

	if (mask != IIO_CHAN_INFO_CALIBSCALE)
		return -EINVAL;
	if (val < 0 || val2 < 0 || (!val && !val2) || val >= TSL2522_MAX_CALIBSCALE)
		return -EINVAL;

	guard(mutex)(&data->lock);
	data->calibscale = val * MICRO + val2;

	return 0;
}

static const struct iio_info tsl2522_info = {
	.read_raw = tsl2522_read_raw,
	.write_raw = tsl2522_write_raw,
};

#define TSL2522_INTENSITY						\
	.type = IIO_INTENSITY,						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_HARDWAREGAIN)

static const struct iio_chan_spec tsl2522_channels[] = {
	{
		TSL2522_INTENSITY,
		.address = TSL2522_PHOTOPIC,
	},
	{
		TSL2522_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_IR,
		.address = TSL2522_INFRARED,
	},
	/* Last: left out where nobody says how counts become lux */
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED) |
				      BIT(IIO_CHAN_INFO_CALIBSCALE),
	},
};

static int tsl2522_parse_lux(struct device *dev, struct tsl2522_data *data)
{
	u32 cells[TSL2522_MAX_LUX_ENTRIES * 4];
	int num, ret;

	num = device_property_count_u32(dev, "ams,lux-coefficients");
	if (num == -EINVAL)
		return 0;
	if (num <= 0 || num % 4 || num > ARRAY_SIZE(cells))
		return dev_err_probe(dev, -EINVAL, "bad ams,lux-coefficients\n");

	ret = device_property_read_u32_array(dev, "ams,lux-coefficients", cells, num);
	if (ret)
		return ret;

	data->num_lux = num / 4;
	for (unsigned int i = 0; i < data->num_lux; i++) {
		data->lux[i].max_ratio = cells[4 * i];
		data->lux[i].photopic = cells[4 * i + 1];
		data->lux[i].infrared = cells[4 * i + 2];
		data->lux[i].scale = cells[4 * i + 3];
		/* Keeps tsl2522_lux_micro() within 64 bits */
		if (data->lux[i].photopic > MICRO || data->lux[i].infrared > MICRO ||
		    data->lux[i].scale > TSL2522_MAX_LUX_SCALE)
			return dev_err_probe(dev, -EINVAL,
					     "ams,lux-coefficients out of range\n");
	}

	return 0;
}

static void tsl2522_power_off(void *data)
{
	tsl2522_stop(data);
}

static int tsl2522_reset(struct tsl2522_data *data)
{
	unsigned int enable;
	int ret;

	/* The reset needs the oscillator */
	ret = regmap_write(data->regmap, TSL2522_REG_ENABLE, TSL2522_ENABLE_PON);
	if (ret)
		return ret;
	fsleep(USEC_PER_MSEC);

	/* The chip may be gone before it acknowledges, so look at the result */
	regmap_write(data->regmap, TSL2522_REG_CONTROL, TSL2522_CONTROL_SOFT_RESET);
	fsleep(2 * USEC_PER_MSEC);

	ret = regmap_read(data->regmap, TSL2522_REG_ENABLE, &enable);
	if (ret)
		return ret;
	if (enable)
		return -EIO;

	return regmap_multi_reg_write(data->regmap, tsl2522_config,
				      ARRAY_SIZE(tsl2522_config));
}

static int tsl2522_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct tsl2522_data *data;
	unsigned int id;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->calibscale = MICRO;
	i2c_set_clientdata(client, data);

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	ret = tsl2522_parse_lux(dev, data);
	if (ret)
		return ret;

	data->regmap = devm_regmap_init_i2c(client, &tsl2522_regmap_config);
	if (IS_ERR(data->regmap))
		return dev_err_probe(dev, PTR_ERR(data->regmap), "no regmap\n");

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "no vdd\n");
	fsleep(USEC_PER_MSEC);

	ret = regmap_read(data->regmap, TSL2522_REG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "no answer\n");
	if (id != TSL2522_ID)
		return dev_err_probe(dev, -ENODEV, "unknown ID 0x%02x\n", id);

	ret = tsl2522_reset(data);
	if (ret)
		return dev_err_probe(dev, ret, "reset failed\n");

	ret = devm_add_action_or_reset(dev, tsl2522_power_off, data);
	if (ret)
		return ret;

	/* Off until somebody reads */
	pm_runtime_set_autosuspend_delay(dev, TSL2522_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	indio_dev->name = "tsl2522";
	indio_dev->info = &tsl2522_info;
	indio_dev->channels = tsl2522_channels;
	indio_dev->num_channels = ARRAY_SIZE(tsl2522_channels);
	if (!data->num_lux)
		indio_dev->num_channels--;
	indio_dev->modes = INDIO_DIRECT_MODE;

	return devm_iio_device_register(dev, indio_dev);
}

static int tsl2522_runtime_suspend(struct device *dev)
{
	/*
	 * One failed transfer returned from here would block runtime PM, and
	 * with it every read, until the next probe. A chip that did not stop
	 * only goes on drawing 0.2 mA, and tsl2522_start() stops it first.
	 */
	tsl2522_stop(dev_get_drvdata(dev));

	return 0;
}

static int tsl2522_runtime_resume(struct device *dev)
{
	return tsl2522_start(dev_get_drvdata(dev));
}

static DEFINE_RUNTIME_DEV_PM_OPS(tsl2522_pm_ops, tsl2522_runtime_suspend,
				 tsl2522_runtime_resume, NULL);

static const struct of_device_id tsl2522_of_match[] = {
	{ .compatible = "ams,tsl2522" },
	{ }
};
MODULE_DEVICE_TABLE(of, tsl2522_of_match);

static const struct i2c_device_id tsl2522_id[] = {
	{ .name = "tsl2522" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tsl2522_id);

static struct i2c_driver tsl2522_driver = {
	.driver = {
		.name = "tsl2522",
		.of_match_table = tsl2522_of_match,
		.pm = pm_ptr(&tsl2522_pm_ops),
	},
	.probe = tsl2522_probe,
	.id_table = tsl2522_id,
};
module_i2c_driver(tsl2522_driver);

MODULE_DESCRIPTION("ams OSRAM TSL2522 ambient light sensor driver");
MODULE_LICENSE("GPL");
