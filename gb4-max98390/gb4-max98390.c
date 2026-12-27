// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree HDA side-codec driver for the MAX98390 smart amplifiers in the
 * Samsung Galaxy Book4 Pro 14" (940XGK).
 *
 * Clients are named "i2c-MAX98390:00-max98390-hda.N" (serial-multi-instantiate
 * naming, created out of tree by gb4-max98390-smi). Each amp registers an HDA
 * component; it is initialised when the ALC298 fixup binds and the codec
 * subsystem ID is 144d:ca07. Register and DSM data are the CA07 project
 * tables of the Windows ADIAmpDriver.sys (DESIGN.md, S7); DSM volume is
 * capped at the Windows value per role.
 *
 * After init the amp stays disabled (GLOBAL_EN=0, SPK_EN=0); the codec's
 * playback hook enables it on stream open and disables it on close. The
 * amp_enable sysfs attribute shows the state and allows manual control.
 *
 * System sleep: the amps keep their configuration across s2idle (DESIGN.md
 * §14). Suspend switches an enabled amp off; resume re-runs the full init if
 * the DSP lost its state, and switches the amp back on if a stream was open
 * (the HDA PCM is re-prepared, not reopened, so the hook does not fire).
 */

#include <linux/component.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <sound/hda_codec.h>

#include "hda_component.h"
#include "generic.h"

#define GB4_R2000_SOFTWARE_RESET	0x2000
#define GB4_R203A_AMP_EN		0x203a
#define GB4_R23BA_DSM_VOL_CTRL		0x23ba
#define GB4_R23E1_DSP_GLOBAL_EN		0x23e1
#define GB4_R23FF_GLOBAL_EN		0x23ff
#define GB4_R24FF_REV_ID		0x24ff

#define GB4_REV_ID			0x42
#define GB4_CODEC_SSID			0x144dca07
/* DSM_VOL_CTRL: dB = -80 + 0.5 * val; caps are the Windows CA07 values */
#define GB4_WOOFER_DSM_VOL_MAX		0x98
#define GB4_TWEETER_DSM_VOL_MAX		0x8d

struct gb4_bq_word {
	unsigned int reg;
	u8 val[4];
};

#include "gb4-max98390-tables.h"

struct gb4_amp_data {
	unsigned short addr;
	bool tweeter;
	const struct reg_sequence *pre;
	unsigned int num_pre;
	const struct gb4_bq_word *bq;
	unsigned int num_bq;
};

#define GB4_AMP(a, tw) { 0x##a, tw, gb4_pre_##a, ARRAY_SIZE(gb4_pre_##a), \
			 gb4_bq_##a, ARRAY_SIZE(gb4_bq_##a) }

/* Component index (ACPI I2cSerialBus resource order) -> amp */
static const struct gb4_amp_data gb4_amps[] = {
	GB4_AMP(38, false),
	GB4_AMP(39, false),
	GB4_AMP(3c, true),
	GB4_AMP(3d, true),
};

static unsigned int woofer_dsm_vol = GB4_WOOFER_DSM_VOL_MAX;
module_param(woofer_dsm_vol, uint, 0444);
MODULE_PARM_DESC(woofer_dsm_vol, "Woofer DSM_VOL_CTRL, capped at 0x98 (default 0x98 = -4 dB, Windows CA07)");

static unsigned int tweeter_dsm_vol = GB4_TWEETER_DSM_VOL_MAX;
module_param(tweeter_dsm_vol, uint, 0444);
MODULE_PARM_DESC(tweeter_dsm_vol, "Tweeter DSM_VOL_CTRL, capped at 0x8d (default 0x8d = -9.5 dB, Windows CA07)");

struct gb4_amp {
	struct device *dev;
	struct regmap *regmap;
	const struct gb4_amp_data *data;
	int index;
	struct mutex lock;
	bool initialised;
	bool enabled;
	bool resume_on;
	unsigned int suspend_vol;
};

static const struct regmap_config gb4_max98390_regmap = {
	.reg_bits	= 16,
	.val_bits	= 8,
	.max_register	= GB4_R24FF_REV_ID,
	.cache_type	= REGCACHE_NONE,
};

static int gb4_expect(struct gb4_amp *amp, unsigned int reg, unsigned int want)
{
	unsigned int val;
	int ret;

	ret = regmap_read(amp->regmap, reg, &val);
	if (ret)
		return ret;
	if (val != want) {
		dev_err(amp->dev, "reg 0x%04x reads 0x%02x, expected 0x%02x\n",
			reg, val, want);
		return -EIO;
	}
	return 0;
}

static int gb4_amp_init(struct gb4_amp *amp, const struct gb4_amp_data *d)
{
	unsigned int i, val, vol;
	u8 rb[4];
	int ret;

	if (d->tweeter)
		vol = min(tweeter_dsm_vol, GB4_TWEETER_DSM_VOL_MAX);
	else
		vol = min(woofer_dsm_vol, GB4_WOOFER_DSM_VOL_MAX);

	for (i = 0; i < d->num_pre; i++) {
		val = d->pre[i].def;
		if (d->pre[i].reg == GB4_R23BA_DSM_VOL_CTRL)
			val = vol;

		ret = regmap_write(amp->regmap, d->pre[i].reg, val);
		if (ret)
			return ret;

		/* reset settle time, as in sound/soc/codecs/max98390.c */
		if (d->pre[i].reg == GB4_R2000_SOFTWARE_RESET)
			msleep(20);
	}

	ret = gb4_expect(amp, GB4_R203A_AMP_EN, 0x80);
	if (!ret)
		ret = gb4_expect(amp, GB4_R23E1_DSP_GLOBAL_EN, 0x00);
	if (ret)
		return ret;

	for (i = 0; i < d->num_bq; i++) {
		ret = regmap_bulk_write(amp->regmap, d->bq[i].reg, d->bq[i].val, 4);
		if (ret)
			return ret;
		ret = regmap_bulk_read(amp->regmap, d->bq[i].reg, rb, 4);
		if (ret)
			return ret;
		if (memcmp(rb, d->bq[i].val, 4)) {
			dev_err(amp->dev, "DSM word 0x%04x read-back mismatch\n",
				d->bq[i].reg);
			return -EIO;
		}
	}

	ret = regmap_write(amp->regmap, GB4_R23E1_DSP_GLOBAL_EN, 0x01);
	if (!ret)
		ret = gb4_expect(amp, GB4_R23E1_DSP_GLOBAL_EN, 0x01);
	if (!ret)
		ret = gb4_expect(amp, GB4_R23BA_DSM_VOL_CTRL, vol);
	if (!ret)
		ret = gb4_expect(amp, GB4_R23FF_GLOBAL_EN, 0x00);
	if (ret)
		return ret;

	dev_info(amp->dev, "initialised (%u regs, %u DSM words, DSM_VOL 0x%02x), amp disabled\n",
		 d->num_pre, d->num_bq, vol);
	return 0;
}

/* Enable/disable order as observed in S1 and alc298_samsung_v2_*_amps() */
static int gb4_amp_set(struct gb4_amp *amp, bool on)
{
	int ret;

	if (on) {
		ret = regmap_write(amp->regmap, GB4_R203A_AMP_EN, 0x81);
		if (!ret)
			ret = regmap_write(amp->regmap, GB4_R23FF_GLOBAL_EN, 0x01);
	} else {
		ret = regmap_write(amp->regmap, GB4_R23FF_GLOBAL_EN, 0x00);
		if (!ret)
			ret = regmap_write(amp->regmap, GB4_R203A_AMP_EN, 0x80);
	}
	if (!ret)
		amp->enabled = on;
	return ret;
}

static ssize_t amp_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", amp->enabled);
}

static ssize_t amp_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	mutex_lock(&amp->lock);
	if (!amp->initialised)
		ret = -EPERM;
	else
		ret = gb4_amp_set(amp, on);
	mutex_unlock(&amp->lock);

	if (!ret)
		dev_info(dev, "amp %s\n", on ? "enabled" : "disabled");
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(amp_enable);

/*
 * Runtime DSM volume (DSM_VOL_CTRL, also a runtime "Digital Volume" control
 * in sound/soc/codecs/max98390.c), capped at the Windows value for the role.
 */
static ssize_t dsm_vol_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = regmap_read(amp->regmap, GB4_R23BA_DSM_VOL_CTRL, &val);
	if (ret)
		return ret;
	return sysfs_emit(buf, "0x%02x\n", val);
}

static ssize_t dsm_vol_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	unsigned int val, max;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	max = amp->data->tweeter ? GB4_TWEETER_DSM_VOL_MAX : GB4_WOOFER_DSM_VOL_MAX;
	if (val > max)
		return -EINVAL;

	mutex_lock(&amp->lock);
	if (!amp->initialised)
		ret = -EPERM;
	else
		ret = regmap_write(amp->regmap, GB4_R23BA_DSM_VOL_CTRL, val);
	if (!ret)
		ret = gb4_expect(amp, GB4_R23BA_DSM_VOL_CTRL, val);
	mutex_unlock(&amp->lock);

	if (!ret)
		dev_info(dev, "DSM_VOL 0x%02x\n", val);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(dsm_vol);

static struct attribute *gb4_attrs[] = {
	&dev_attr_amp_enable.attr,
	&dev_attr_dsm_vol.attr,
	NULL
};
ATTRIBUTE_GROUPS(gb4);

static void gb4_playback_hook(struct device *dev, int action)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	int ret;

	if (action != HDA_GEN_PCM_ACT_OPEN && action != HDA_GEN_PCM_ACT_CLOSE)
		return;

	mutex_lock(&amp->lock);
	ret = amp->initialised ? gb4_amp_set(amp, action == HDA_GEN_PCM_ACT_OPEN) : 0;
	mutex_unlock(&amp->lock);

	if (ret)
		dev_err(dev, "failed to %s amp: %d\n",
			action == HDA_GEN_PCM_ACT_OPEN ? "enable" : "disable", ret);
	else
		dev_dbg(dev, "amp %s\n", action == HDA_GEN_PCM_ACT_OPEN ? "on" : "off");
}

static int gb4_bind(struct device *dev, struct device *master, void *master_data)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	struct hda_component_parent *parent = master_data;
	struct hda_component *comp;
	int ret = 0;

	comp = hda_component_from_index(parent, amp->index);
	if (!comp)
		return -EINVAL;

	if (parent->codec->core.subsystem_id != GB4_CODEC_SSID) {
		dev_err(dev, "codec SSID %08x has no amp tables\n",
			parent->codec->core.subsystem_id);
		return -ENODEV;
	}

	mutex_lock(&amp->lock);
	if (!amp->initialised) {
		ret = gb4_amp_init(amp, amp->data);
		if (ret) {
			/* leave the amp in its safe state */
			regmap_write(amp->regmap, GB4_R23FF_GLOBAL_EN, 0x00);
			regmap_write(amp->regmap, GB4_R203A_AMP_EN, 0x80);
		} else {
			amp->initialised = true;
		}
	}
	mutex_unlock(&amp->lock);
	if (ret)
		return ret;

	comp->dev = dev;
	strscpy(comp->name, dev_name(dev), sizeof(comp->name));
	comp->playback_hook = gb4_playback_hook;

	dev_info(dev, "bound to %s as component %d\n", dev_name(master), amp->index);
	return 0;
}

static void gb4_unbind(struct device *dev, struct device *master, void *master_data)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	struct hda_component_parent *parent = master_data;
	struct hda_component *comp = hda_component_from_index(parent, amp->index);

	mutex_lock(&amp->lock);
	if (amp->initialised)
		gb4_amp_set(amp, false);
	mutex_unlock(&amp->lock);

	if (comp && comp->dev == dev) {
		comp->dev = NULL;
		memset(comp->name, 0, sizeof(comp->name));
		comp->playback_hook = NULL;
	}
}

static const struct component_ops gb4_comp_ops = {
	.bind	= gb4_bind,
	.unbind	= gb4_unbind,
};

static int gb4_max98390_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gb4_amp *amp;
	const char *suffix;
	unsigned int rev;
	int ret;

	amp = devm_kzalloc(dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->dev = dev;
	mutex_init(&amp->lock);
	i2c_set_clientdata(client, amp);

	/* "i2c-MAX98390:00-max98390-hda.N": N is the ACPI resource index */
	suffix = strrchr(dev_name(dev), '.');
	if (!suffix || kstrtoint(suffix + 1, 10, &amp->index) ||
	    amp->index < 0 || amp->index >= ARRAY_SIZE(gb4_amps))
		return dev_err_probe(dev, -ENODEV, "no amp index in device name\n");
	amp->data = &gb4_amps[amp->index];
	if (amp->data->addr != client->addr)
		return dev_err_probe(dev, -ENODEV, "index %d expects address 0x%02x\n",
				     amp->index, amp->data->addr);

	amp->regmap = devm_regmap_init_i2c(client, &gb4_max98390_regmap);
	if (IS_ERR(amp->regmap))
		return dev_err_probe(dev, PTR_ERR(amp->regmap),
				     "regmap init failed\n");

	ret = regmap_read(amp->regmap, GB4_R24FF_REV_ID, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read REV_ID\n");
	if (rev != GB4_REV_ID)
		return dev_err_probe(dev, -ENODEV, "unexpected REV_ID 0x%02x\n", rev);

	dev_info(dev, "MAX98390 at 0x%02x (%s): REV_ID 0x%02x\n", client->addr,
		 amp->data->tweeter ? "tweeter" : "woofer", rev);

	return component_add(dev, &gb4_comp_ops);
}

static void gb4_max98390_remove(struct i2c_client *client)
{
	struct gb4_amp *amp = i2c_get_clientdata(client);

	component_del(&client->dev, &gb4_comp_ops);

	mutex_lock(&amp->lock);
	if (amp->initialised)
		gb4_amp_set(amp, false);
	mutex_unlock(&amp->lock);
}

static int gb4_max98390_suspend(struct device *dev)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&amp->lock);
	amp->resume_on = amp->enabled;
	if (amp->initialised) {
		ret = regmap_read(amp->regmap, GB4_R23BA_DSM_VOL_CTRL,
				  &amp->suspend_vol);
		if (!ret && amp->enabled)
			ret = gb4_amp_set(amp, false);
	}
	mutex_unlock(&amp->lock);

	/* never block system suspend; resume re-checks the amp state */
	if (ret)
		dev_err(dev, "suspend failed: %d\n", ret);
	return 0;
}

static int gb4_max98390_resume(struct device *dev)
{
	struct gb4_amp *amp = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&amp->lock);
	if (!amp->initialised)
		goto out;

	/* DSP still running with the volume we left: configuration retained */
	if (gb4_expect(amp, GB4_R23E1_DSP_GLOBAL_EN, 0x01) ||
	    gb4_expect(amp, GB4_R23BA_DSM_VOL_CTRL, amp->suspend_vol)) {
		dev_warn(dev, "configuration lost in suspend, re-initialising\n");
		ret = gb4_amp_init(amp, amp->data);
		if (ret) {
			amp->initialised = false;
			regmap_write(amp->regmap, GB4_R23FF_GLOBAL_EN, 0x00);
			regmap_write(amp->regmap, GB4_R203A_AMP_EN, 0x80);
			goto out;
		}
	}

	if (amp->resume_on)
		ret = gb4_amp_set(amp, true);
out:
	mutex_unlock(&amp->lock);

	if (ret)
		dev_err(dev, "resume failed: %d\n", ret);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(gb4_max98390_pm, gb4_max98390_suspend,
				gb4_max98390_resume);

static const struct i2c_device_id gb4_max98390_i2c_id[] = {
	{ "max98390-hda" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gb4_max98390_i2c_id);

static struct i2c_driver gb4_max98390_driver = {
	.driver = {
		.name			= "gb4-max98390",
		.dev_groups		= gb4_groups,
		.pm			= pm_sleep_ptr(&gb4_max98390_pm),
	},
	.probe		= gb4_max98390_probe,
	.remove		= gb4_max98390_remove,
	.id_table	= gb4_max98390_i2c_id,
};
module_i2c_driver(gb4_max98390_driver);

MODULE_DESCRIPTION("MAX98390 bring-up driver for Samsung Galaxy Book4 Pro 14");
MODULE_LICENSE("GPL");
