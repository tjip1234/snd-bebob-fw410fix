// SPDX-License-Identifier: GPL-2.0-only
/*
 * bebob_maudio_fw410.c - mixer controls and front-panel knob for
 *                        M-Audio FireWire 410
 *
 * The device exposes AV/C audio-subunit feature function blocks for its
 * outputs (IDs as used by FFADO's ffado-mixer):
 *   0x0a..0x0d  analog out 1/2 .. 7/8   volume -127..0 dB
 *   0x0e        S/PDIF out              volume -inf..0 dB
 *   0x0f        headphone               volume  -48..0 dB
 * The blocks also accept MUTE commands but the audio is not affected (verified
 * with a loopback), so no mute switches are offered; -127 dB is silent.
 * Volume values are s16 in 1/256 dB. Channel 0 of each block is a master
 * channel which applies on top of channel 1 (left) and 2 (right).
 *
 * The free-spinning MASTER VOLUME encoder on the front panel is not acted on
 * by the firmware. Its state is reported in the M-Audio meter block at
 * 0xffc700600000, byte 73: 0 idle, 1 turning clockwise, 2 counter-clockwise.
 * It is polled here and drives the "Master Playback Volume" control, which
 * writes channel 0 of the four analog output blocks.
 */

#include "./bebob.h"
#include <sound/control.h>
#include <sound/tlv.h>

#define FW410_METER_ADDR	0xffc700600000ULL
#define FW410_METER_LEN		76
#define FW410_KNOB_BYTE		73

/*
 * ALSA control value unit: 1 dB = 256 device units. The device ignores finer
 * steps (measured: -0.5 and -0.75 dB give 0 dB, -1.25 gives -1 dB).
 */
#define UNIT_SHIFT		8
#define TO_DEV(v)		((s16)((v) * (1 << UNIT_SHIFT)))
#define TO_CTL(v)		((long)(v) >> UNIT_SHIFT)

static bool knob = true;
module_param(knob, bool, 0444);
MODULE_PARM_DESC(knob, "FireWire 410: front panel knob drives Master volume (default: true)");

static unsigned int knob_step = 2;
module_param(knob_step, uint, 0644);
MODULE_PARM_DESC(knob_step, "FireWire 410: Master change per knob poll while turning, in dB (default: 2)");

static unsigned int knob_poll_ms = 50;
module_param(knob_poll_ms, uint, 0644);
MODULE_PARM_DESC(knob_poll_ms, "FireWire 410: knob poll interval in ms (default: 50)");

enum fw410_range { RANGE_ANALOG, RANGE_SPDIF, RANGE_HP };

static const struct {
	const char *name;
	u8 fb_id;
	enum fw410_range range;
} fw410_outs[] = {
	{ "Analog Out 1/2",	0x0a, RANGE_ANALOG },
	{ "Analog Out 3/4",	0x0b, RANGE_ANALOG },
	{ "Analog Out 5/6",	0x0c, RANGE_ANALOG },
	{ "Analog Out 7/8",	0x0d, RANGE_ANALOG },
	{ "S/PDIF Out",		0x0e, RANGE_SPDIF },
	{ "Headphone",		0x0f, RANGE_HP },
};
#define FW410_OUTS		ARRAY_SIZE(fw410_outs)
#define FW410_ANALOG_OUTS	4

/* minimum in device units (1/256 dB), as reported by the device */
static const s16 range_min[] = {
	[RANGE_ANALOG]	= -127 * 256,	/* 0x8100 */
	[RANGE_SPDIF]	= -128 * 256,	/* 0x8000, means -inf */
	[RANGE_HP]	= -48 * 256,	/* 0xd000 */
};

static const DECLARE_TLV_DB_SCALE(tlv_analog, -12700, 100, 0);
static const DECLARE_TLV_DB_SCALE(tlv_spdif, -12800, 100, 1);
static const DECLARE_TLV_DB_SCALE(tlv_hp, -4800, 100, 0);
static const unsigned int *const range_tlv[] = {
	[RANGE_ANALOG]	= tlv_analog,
	[RANGE_SPDIF]	= tlv_spdif,
	[RANGE_HP]	= tlv_hp,
};

struct fw410_mixer {
	struct snd_bebob *bebob;
	struct mutex lock;
	s16 vol[FW410_OUTS][2];		/* device units */
	s16 master;			/* device units, channel 0 of analog outs */
	struct snd_kcontrol *master_ctl;
	struct delayed_work knob_work;
	bool knob_running;
	u8 *meter_buf;
};

enum { CTL_READ, CTL_WRITE };

static int fw410_avc_feature(struct fw_unit *unit, u8 fb_id, u8 channel,
			     u8 selector, s16 *value, int action)
{
	unsigned int len = selector == 0x02 ? 12 : 11;	/* volume : mute */
	u8 *buf;
	int err;

	buf = kmalloc(12, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = action == CTL_READ ? 0x01 : 0x00;	/* STATUS : CONTROL */
	buf[1] = 0x08;		/* audio subunit 0 */
	buf[2] = 0xb8;		/* FUNCTION BLOCK */
	buf[3] = 0x81;		/* feature */
	buf[4] = fb_id;
	buf[5] = 0x10;		/* current */
	buf[6] = 0x02;		/* selector length */
	buf[7] = channel;
	buf[8] = selector;	/* 0x01 mute, 0x02 volume */
	if (selector == 0x02) {
		buf[9] = 0x02;
		if (action == CTL_READ) {
			buf[10] = 0xff;
			buf[11] = 0xff;
		} else {
			buf[10] = (u16)*value >> 8;
			buf[11] = (u16)*value & 0xff;
		}
	} else {
		buf[9] = 0x01;
		if (action == CTL_READ)
			buf[10] = 0xff;
		else
			buf[10] = *value ? 0x70 : 0x60;
	}

	err = fcp_avc_transaction(unit, buf, len, buf, len,
				  BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5) |
				  BIT(6) | BIT(7) | BIT(8) | BIT(9));
	if (err < 0)
		goto end;
	if (err < len) {
		err = -EIO;
		goto end;
	}
	if (buf[0] != (action == CTL_READ ? 0x0c : 0x09)) {	/* STABLE : ACCEPTED */
		err = buf[0] == 0x08 ? -ENOSYS : -EIO;
		goto end;
	}
	if (action == CTL_READ) {
		if (selector == 0x02)
			*value = (s16)((buf[10] << 8) | buf[11]);
		else
			*value = buf[10] == 0x70;
	}
	err = 0;
end:
	kfree(buf);
	return err;
}

static int fw410_write_vol(struct fw410_mixer *m, unsigned int out,
			   unsigned int channel, s16 value)
{
	return fw410_avc_feature(m->bebob->unit, fw410_outs[out].fb_id, channel,
				 0x02, &value, CTL_WRITE);
}

static int fw410_write_master(struct fw410_mixer *m, s16 value)
{
	unsigned int i;
	int err;

	for (i = 0; i < FW410_ANALOG_OUTS; i++) {
		err = fw410_write_vol(m, i, 0, value);
		if (err < 0)
			return err;
	}
	return 0;
}

/* volume controls: private_value = output index */
static int fw410_vol_info(struct snd_kcontrol *ctl, struct snd_ctl_elem_info *info)
{
	unsigned int out = ctl->private_value;

	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 2;
	info->value.integer.min = TO_CTL(range_min[fw410_outs[out].range]);
	info->value.integer.max = 0;
	return 0;
}

static int fw410_vol_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *uv)
{
	struct fw410_mixer *m = ctl->private_data;
	unsigned int out = ctl->private_value;

	mutex_lock(&m->lock);
	uv->value.integer.value[0] = TO_CTL(m->vol[out][0]);
	uv->value.integer.value[1] = TO_CTL(m->vol[out][1]);
	mutex_unlock(&m->lock);
	return 0;
}

static int fw410_vol_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *uv)
{
	struct fw410_mixer *m = ctl->private_data;
	unsigned int out = ctl->private_value;
	long min = TO_CTL(range_min[fw410_outs[out].range]);
	int changed = 0, err = 0;
	unsigned int ch;

	for (ch = 0; ch < 2; ch++) {
		long v = uv->value.integer.value[ch];

		if (v < min || v > 0)
			return -EINVAL;
	}

	mutex_lock(&m->lock);
	for (ch = 0; ch < 2; ch++) {
		s16 v = TO_DEV(uv->value.integer.value[ch]);

		if (v == m->vol[out][ch])
			continue;
		err = fw410_write_vol(m, out, ch + 1, v);
		if (err < 0)
			break;
		m->vol[out][ch] = v;
		changed = 1;
	}
	mutex_unlock(&m->lock);

	return err < 0 ? err : changed;
}

static int fw410_master_info(struct snd_kcontrol *ctl, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 1;
	info->value.integer.min = TO_CTL(range_min[RANGE_ANALOG]);
	info->value.integer.max = 0;
	return 0;
}

static int fw410_master_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *uv)
{
	struct fw410_mixer *m = ctl->private_data;

	mutex_lock(&m->lock);
	uv->value.integer.value[0] = TO_CTL(m->master);
	mutex_unlock(&m->lock);
	return 0;
}

static int fw410_set_master(struct fw410_mixer *m, long v)
{
	s16 old;
	int err;

	lockdep_assert_held(&m->lock);
	if (v < TO_CTL(range_min[RANGE_ANALOG]))
		v = TO_CTL(range_min[RANGE_ANALOG]);
	if (v > 0)
		v = 0;
	if (TO_DEV(v) == m->master)
		return 0;
	old = m->master;
	m->master = TO_DEV(v);
	err = fw410_write_master(m, m->master);
	if (err < 0) {
		m->master = old;
		/* best effort to keep all four outputs consistent */
		fw410_write_master(m, old);
		return err;
	}
	return 1;
}

static int fw410_master_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *uv)
{
	struct fw410_mixer *m = ctl->private_data;
	long v = uv->value.integer.value[0];
	int err;

	if (v < TO_CTL(range_min[RANGE_ANALOG]) || v > 0)
		return -EINVAL;
	mutex_lock(&m->lock);
	err = fw410_set_master(m, v);
	mutex_unlock(&m->lock);
	return err;
}

static void fw410_knob_work(struct work_struct *work)
{
	struct fw410_mixer *m = container_of(to_delayed_work(work),
					     struct fw410_mixer, knob_work);
	int err, changed = 0;
	long delta = 0;

	err = snd_fw_transaction(m->bebob->unit, TCODE_READ_BLOCK_REQUEST,
				 FW410_METER_ADDR, m->meter_buf, FW410_METER_LEN,
				 FW_QUIET);
	if (err == 0) {
		switch (m->meter_buf[FW410_KNOB_BYTE]) {
		case 1:
			delta = knob_step;
			break;
		case 2:
			delta = -(long)knob_step;
			break;
		}
	}

	if (delta) {
		mutex_lock(&m->lock);
		changed = fw410_set_master(m, TO_CTL(m->master) + delta);
		mutex_unlock(&m->lock);
		if (changed > 0)
			snd_ctl_notify(m->bebob->card, SNDRV_CTL_EVENT_MASK_VALUE,
				       &m->master_ctl->id);
	}

	if (READ_ONCE(m->knob_running))
		schedule_delayed_work(&m->knob_work,
				      msecs_to_jiffies(max(knob_poll_ms, 10u)));
}

static int fw410_add_ctl(struct fw410_mixer *m, struct snd_kcontrol_new *tmpl,
			 struct snd_kcontrol **out)
{
	struct snd_kcontrol *ctl = snd_ctl_new1(tmpl, m);
	int err;

	if (!ctl)
		return -ENOMEM;
	err = snd_ctl_add(m->bebob->card, ctl);
	if (err < 0)
		return err;
	if (out)
		*out = ctl;
	return 0;
}

int snd_bebob_maudio_fw410_create_mixer(struct snd_bebob *bebob)
{
	struct fw410_mixer *m;
	char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
	unsigned int i, ch;
	s16 v;
	int err;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->meter_buf = kmalloc(FW410_METER_LEN, GFP_KERNEL);
	if (!m->meter_buf) {
		kfree(m);
		return -ENOMEM;
	}
	m->bebob = bebob;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->knob_work, fw410_knob_work);
	bebob->fw410_mixer = m;

	/* the per-output volumes keep what the device holds */
	for (i = 0; i < FW410_OUTS; i++) {
		for (ch = 0; ch < 2; ch++) {
			err = fw410_avc_feature(bebob->unit, fw410_outs[i].fb_id,
						ch + 1, 0x02, &v, CTL_READ);
			if (err < 0)
				goto fail;
			v = clamp_t(s16, v, range_min[fw410_outs[i].range], 0);
			m->vol[i][ch] = TO_DEV(TO_CTL(v));
		}
	}
	/* the master (knob) always starts at 0 dB, the loudest setting */
	m->master = 0;
	/* write it to all four analog outputs */
	err = fw410_write_master(m, m->master);
	if (err < 0)
		goto fail;

	{
		struct snd_kcontrol_new tmpl = {
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Master Playback Volume",
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = fw410_master_info,
			.get = fw410_master_get,
			.put = fw410_master_put,
			.tlv = { .p = tlv_analog },
		};
		err = fw410_add_ctl(m, &tmpl, &m->master_ctl);
		if (err < 0)
			goto fail;
	}

	for (i = 0; i < FW410_OUTS; i++) {
		struct snd_kcontrol_new tmpl = {
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = name,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = fw410_vol_info,
			.get = fw410_vol_get,
			.put = fw410_vol_put,
			.private_value = i,
			.tlv = { .p = range_tlv[fw410_outs[i].range] },
		};

		snprintf(name, sizeof(name), "%s Playback Volume", fw410_outs[i].name);
		err = fw410_add_ctl(m, &tmpl, NULL);
		if (err < 0)
			goto fail;
	}

	return 0;
fail:
	/*
	 * Controls already added stay with the card and still point at m, so
	 * keep m until the card is freed; only the knob is not started.
	 */
	dev_warn(&bebob->unit->device, "FW410 mixer unavailable: %d\n", err);
	return err;
}

void snd_bebob_maudio_fw410_start_knob(struct snd_bebob *bebob)
{
	struct fw410_mixer *m = bebob->fw410_mixer;

	if (!m || !knob || !m->master_ctl)
		return;
	WRITE_ONCE(m->knob_running, true);
	schedule_delayed_work(&m->knob_work, msecs_to_jiffies(knob_poll_ms));
}

void snd_bebob_maudio_fw410_stop_knob(struct snd_bebob *bebob)
{
	struct fw410_mixer *m = bebob->fw410_mixer;

	if (!m)
		return;
	WRITE_ONCE(m->knob_running, false);
	cancel_delayed_work_sync(&m->knob_work);
}

void snd_bebob_maudio_fw410_free_mixer(struct snd_bebob *bebob)
{
	struct fw410_mixer *m = bebob->fw410_mixer;

	if (!m)
		return;
	snd_bebob_maudio_fw410_stop_knob(bebob);
	mutex_destroy(&m->lock);
	kfree(m->meter_buf);
	kfree(m);
	bebob->fw410_mixer = NULL;
}
