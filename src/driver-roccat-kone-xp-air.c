/*
 * Roccat / Turtle Beach Kone XP Air, through its wireless receiver.
 *
 * Copyright © 2026 NeoRGB contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * The protocol is documented by the Kone XP Air Manager for macOS
 * (https://github.com/Keksuccino/Kone-XP-Air-Manager-MacOS, public domain).
 *
 * Everything goes through feature report 0x06, 30 bytes:
 *   06 01 <command> <06 write | 07 read> <length> <up to 25 bytes>
 * and answers carry 08 in place of 07.  Records longer than 25 bytes are
 * moved in pieces, each selected by a write of <piece> <profile>.
 * Command 0x49 holds the factory reset and is not used here.
 */

#include "config.h"
#include <assert.h>
#include <errno.h>
#include <linux/input.h>
#include <stdbool.h>
#include <string.h>
#include <sys/file.h>

#include "libratbag-private.h"
#include "libratbag-hidraw.h"
#include "shared-macro.h"

#define KONE_REPORT_ID		0x06
#define KONE_REPORT_SIZE	30
#define KONE_PAYLOAD_MAX	25
#define KONE_CONTEXT_MOUSE	0x01
#define KONE_OP_WRITE		0x06
#define KONE_OP_READ		0x07
#define KONE_OP_ANSWER		0x08

#define KONE_CMD_PROFILE	0x45
#define KONE_CMD_SETTINGS	0x46
#define KONE_CMD_BUTTONS	0x47

#define KONE_PROFILE_MAX	5
#define KONE_NUM_DPI		5
#define KONE_NUM_BUTTONS	30	/* 15, and the same 15 with Easy-Shift held */
#define KONE_NUM_LED		1	/* the zones are driven together */

#define KONE_SETTINGS_SIZE	78
#define KONE_BUTTONS_SIZE	125

/* offsets in the settings record */
#define KONE_DPI_MASK		5
#define KONE_DPI_ACTIVE		6
#define KONE_DPI		7
#define KONE_ANGLE_SNAPPING	27
#define KONE_RATE		29
#define KONE_EFFECT		30
#define KONE_BRIGHTNESS		32
#define KONE_ZONES		36	/* 7 of <zone> <alpha> <red> <green> <blue> */
#define KONE_COLORED_ZONES	6

#define KONE_EFFECT_OFF		0
#define KONE_EFFECT_ON		1
#define KONE_EFFECT_BREATHING	3
#define KONE_EFFECT_WAVE	10

static const unsigned int kone_rates[] = { 125, 250, 500, 1000 };

/* a key of the keyboard: <0> <HID usage> <0x0600 | modifiers>; only without modifiers here */
#define KONE_ACTION_HOTKEY	0x0600

struct kone_data {
	unsigned int num_profiles;
	uint8_t settings[KONE_PROFILE_MAX][KONE_SETTINGS_SIZE];
	uint8_t buttons[KONE_PROFILE_MAX][KONE_BUTTONS_SIZE];
};

struct kone_action {
	uint16_t code;
	struct ratbag_button_action action;
};

static const struct kone_action kone_actions[] = {
	{ 0x0000, BUTTON_ACTION_NONE },
	{ 0x0101, BUTTON_ACTION_BUTTON(1) },
	{ 0x0102, BUTTON_ACTION_BUTTON(2) },
	{ 0x0103, BUTTON_ACTION_BUTTON(3) },
	{ 0x0104, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_DOUBLECLICK) },
	{ 0x0106, BUTTON_ACTION_BUTTON(4) },
	{ 0x0105, BUTTON_ACTION_BUTTON(5) },
	{ 0x0107, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_LEFT) },
	{ 0x0108, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_RIGHT) },
	{ 0x0109, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP) },
	{ 0x010a, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN) },
	{ 0x0201, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP) },
	{ 0x0202, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_UP) },
	{ 0x0203, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_DOWN) },
	{ 0x0801, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_PROFILE_CYCLE_UP) },
	{ 0x0802, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_PROFILE_UP) },
	{ 0x0803, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_PROFILE_DOWN) },
	{ 0x0a01, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_SECOND_MODE) },
	{ 0x0302, BUTTON_ACTION_KEY(KEY_PREVIOUSSONG) },
	{ 0x0303, BUTTON_ACTION_KEY(KEY_NEXTSONG) },
	{ 0x0304, BUTTON_ACTION_KEY(KEY_PLAYPAUSE) },
	{ 0x0305, BUTTON_ACTION_KEY(KEY_STOPCD) },
	{ 0x0306, BUTTON_ACTION_KEY(KEY_MUTE) },
	{ 0x0307, BUTTON_ACTION_KEY(KEY_VOLUMEUP) },
	{ 0x0308, BUTTON_ACTION_KEY(KEY_VOLUMEDOWN) },
	{ 0x0311, BUTTON_ACTION_KEY(KEY_CALC) },
	{ 0x0312, BUTTON_ACTION_KEY(KEY_MAIL) },
	{ 0x0313, BUTTON_ACTION_KEY(KEY_HOMEPAGE) },
	{ 0x0401, BUTTON_ACTION_KEY(KEY_INSERT) },
	{ 0x0402, BUTTON_ACTION_KEY(KEY_DELETE) },
	{ 0x0403, BUTTON_ACTION_KEY(KEY_HOME) },
	{ 0x0404, BUTTON_ACTION_KEY(KEY_END) },
	{ 0x0405, BUTTON_ACTION_KEY(KEY_PAGEUP) },
	{ 0x0406, BUTTON_ACTION_KEY(KEY_PAGEDOWN) },
	{ 0x0407, BUTTON_ACTION_KEY(KEY_LEFTCTRL) },
	{ 0x0408, BUTTON_ACTION_KEY(KEY_LEFTSHIFT) },
	{ 0x0409, BUTTON_ACTION_KEY(KEY_LEFTALT) },
	{ 0x040a, BUTTON_ACTION_KEY(KEY_LEFTMETA) },
	{ 0x040b, BUTTON_ACTION_KEY(KEY_CAPSLOCK) },
};

/*
 * Another program may talk to the receiver at the same time, for instance to
 * send colors.  An answer that belongs to the other one would be mistaken for
 * ours, so everyone takes this lock on the device node.
 */
static void
kone_lock(struct ratbag_device *device, bool lock)
{
	flock(device->hidraw[0].fd, lock ? LOCK_EX : LOCK_UN);
}

static uint16_t
kone_checksum(const uint8_t *record, size_t size)
{
	uint16_t sum = 0;

	for (size_t i = 0; i < size - 2; i++)
		sum += record[i];

	return sum;
}

static bool
kone_record_is_valid(const uint8_t *record, size_t size, unsigned int profile)
{
	const uint8_t marker = size == KONE_SETTINGS_SIZE ? 0x06 : 0x07;

	return record[0] == marker && record[1] == size && record[2] == profile &&
	       get_unaligned_le_u16(&record[size - 2]) == kone_checksum(record, size);
}

static int
kone_send(struct ratbag_device *device, uint8_t command, uint8_t op,
	  const uint8_t *payload, size_t len)
{
	uint8_t buf[KONE_REPORT_SIZE] = { KONE_REPORT_ID, KONE_CONTEXT_MOUSE, command, op, len };
	int rc = -EIO;

	assert(len <= KONE_PAYLOAD_MAX);
	if (len)
		memcpy(&buf[5], payload, len);

	/* the receiver refuses reports while it is busy with the radio */
	for (int i = 0; i < 5; i++) {
		rc = ratbag_hidraw_set_feature_report(device, KONE_REPORT_ID, buf, sizeof(buf));
		msleep(30);
		if (rc >= 0)
			return 0;
	}

	return rc;
}

static int
kone_ask(struct ratbag_device *device, uint8_t command, uint8_t *payload)
{
	uint8_t buf[KONE_REPORT_SIZE] = { 0 };
	int rc;

	rc = kone_send(device, command, KONE_OP_READ, NULL, 0);
	if (rc)
		return rc;

	msleep(40);
	rc = ratbag_hidraw_get_feature_report(device, KONE_REPORT_ID, buf, sizeof(buf));
	if (rc < 0)
		return rc;

	if (buf[1] != KONE_CONTEXT_MOUSE || buf[2] != command || buf[3] != KONE_OP_ANSWER ||
	    buf[4] == 0 || buf[4] > KONE_PAYLOAD_MAX)
		return -EPROTO;

	memcpy(payload, &buf[5], buf[4]);
	return buf[4];
}

static int
kone_read_record(struct ratbag_device *device, uint8_t command, unsigned int profile,
		 uint8_t *record, size_t size)
{
	uint8_t piece[KONE_PAYLOAD_MAX];
	int rc = -EIO;

	for (int attempt = 0; attempt < 4; attempt++) {
		size_t have = 0;

		for (uint8_t i = 0; have < size; i++) {
			const uint8_t select[] = { i, profile };

			rc = kone_send(device, command, KONE_OP_WRITE, select, sizeof(select));
			if (!rc)
				rc = kone_ask(device, command, piece);
			if (rc < 0)
				break;

			memcpy(&record[have], piece, min((size_t)rc, size - have));
			have += min((size_t)rc, size - have);
		}

		if (have == size && kone_record_is_valid(record, size, profile))
			return 0;
	}

	return rc < 0 ? rc : -EPROTO;
}

static int
kone_store_record(struct ratbag_device *device, uint8_t command, unsigned int profile,
		  const uint8_t *record, size_t size)
{
	uint8_t stored[KONE_BUTTONS_SIZE];
	int rc = -EIO;

	for (int attempt = 0; attempt < 3; attempt++) {
		for (size_t offset = 0; offset < size; offset += KONE_PAYLOAD_MAX) {
			const uint8_t select[] = { offset / KONE_PAYLOAD_MAX, profile };

			rc = kone_send(device, command, KONE_OP_WRITE, select, sizeof(select));
			if (!rc)
				rc = kone_send(device, command, KONE_OP_WRITE, &record[offset],
					       min((size_t)KONE_PAYLOAD_MAX, size - offset));
			if (rc)
				break;
		}

		msleep(150);
		rc = kone_read_record(device, command, profile, stored, size);
		if (!rc && memcmp(stored, record, size) == 0)
			return 0;
	}

	return rc ? rc : -EIO;
}

/*
 * Write the bytes that differ between @old and @wanted into the record as it
 * is in the mouse now: its own buttons may have changed it since we read it.
 */
static int
kone_write_record(struct ratbag_device *device, uint8_t command, unsigned int profile,
		  uint8_t *old, const uint8_t *wanted, size_t size)
{
	uint8_t now[KONE_BUTTONS_SIZE], next[KONE_BUTTONS_SIZE];
	int rc;

	if (memcmp(old, wanted, size - 2) == 0)
		return 0;

	rc = kone_read_record(device, command, profile, now, size);
	if (rc) {
		log_error(device->ratbag, "%s: profile %d cannot be read, nothing was changed\n",
			  device->name, profile);
		return rc;
	}

	memcpy(next, now, size);
	for (size_t i = 3; i < size - 2; i++) {
		if (wanted[i] != old[i])
			next[i] = wanted[i];
	}
	set_unaligned_le_u16(&next[size - 2], kone_checksum(next, size));

	rc = kone_store_record(device, command, profile, next, size);
	if (rc) {
		log_error(device->ratbag, "%s: the mouse did not take profile %d, restoring it\n",
			  device->name, profile);
		if (kone_store_record(device, command, profile, now, size))
			log_error(device->ratbag, "%s: profile %d could not be restored\n",
				  device->name, profile);
		return rc;
	}

	memcpy(old, next, size);
	return 0;
}

static void
kone_read_resolutions(struct ratbag_profile *profile, const uint8_t *settings)
{
	struct ratbag_resolution *resolution;
	unsigned int dpis[300];
	size_t ndpis = 0;

	/* every step up to 6000, every other one up to the 19000 of the sensor */
	for (unsigned int dpi = 50; dpi <= 19000; dpi += dpi < 6000 ? 50 : 100)
		dpis[ndpis++] = dpi;

	ratbag_profile_for_each_resolution(profile, resolution) {
		const uint16_t dpi = get_unaligned_le_u16(&settings[KONE_DPI + 2 * resolution->index]);

		ratbag_resolution_set_dpi_list(resolution, dpis, ndpis);
		ratbag_resolution_set_resolution(resolution, dpi, dpi);
		ratbag_resolution_set_cap(resolution, RATBAG_RESOLUTION_CAP_DISABLE);
		resolution->is_disabled = !(settings[KONE_DPI_MASK] & (1 << resolution->index));
		resolution->is_active = settings[KONE_DPI_ACTIVE] == resolution->index;
	}
}

static void
kone_read_led(struct ratbag_profile *profile, const uint8_t *settings)
{
	struct ratbag_led *led;

	ratbag_profile_for_each_led(profile, led) {
		switch (settings[KONE_EFFECT]) {
		case KONE_EFFECT_OFF:
			led->mode = RATBAG_LED_OFF;
			break;
		case KONE_EFFECT_BREATHING:
			led->mode = RATBAG_LED_BREATHING;
			break;
		case KONE_EFFECT_WAVE:
			led->mode = RATBAG_LED_CYCLE;
			break;
		default:
			led->mode = RATBAG_LED_ON;
			break;
		}

		led->colordepth = RATBAG_LED_COLORDEPTH_RGB_888;
		led->color.red = settings[KONE_ZONES + 2];
		led->color.green = settings[KONE_ZONES + 3];
		led->color.blue = settings[KONE_ZONES + 4];
		led->brightness = settings[KONE_BRIGHTNESS];

		ratbag_led_set_mode_capability(led, RATBAG_LED_OFF);
		ratbag_led_set_mode_capability(led, RATBAG_LED_ON);
		ratbag_led_set_mode_capability(led, RATBAG_LED_CYCLE);
		ratbag_led_set_mode_capability(led, RATBAG_LED_BREATHING);
	}
}

static void
kone_read_buttons(struct ratbag_profile *profile, const uint8_t *buttons)
{
	const struct ratbag_button_action unknown = BUTTON_ACTION_UNKNOWN;
	struct ratbag_button *button;

	ratbag_profile_for_each_button(profile, button) {
		const uint16_t code = get_unaligned_le_u16(&buttons[3 + 4 * button->index + 2]);
		const uint8_t usage = buttons[3 + 4 * button->index + 1];
		const struct ratbag_button_action *action = &unknown;
		struct ratbag_button_action key = BUTTON_ACTION_KEY(0);

		for (size_t i = 0; i < ARRAY_LENGTH(kone_actions); i++) {
			if (kone_actions[i].code == code)
				action = &kone_actions[i].action;
		}

		if (code == KONE_ACTION_HOTKEY) {
			key.action.key = ratbag_hidraw_get_keycode_from_keyboard_usage(profile->device, usage);
			if (key.action.key)
				action = &key;
		}

		ratbag_button_set_action(button, action);
		ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_NONE);
		ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_BUTTON);
		ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_SPECIAL);
		ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_KEY);
	}
}

static int
kone_read_profile(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct kone_data *data = ratbag_get_drv_data(device);
	uint8_t *settings = data->settings[profile->index];
	uint8_t *buttons = data->buttons[profile->index];
	int rc;

	rc = kone_read_record(device, KONE_CMD_SETTINGS, profile->index, settings, KONE_SETTINGS_SIZE);
	if (!rc)
		rc = kone_read_record(device, KONE_CMD_BUTTONS, profile->index, buttons, KONE_BUTTONS_SIZE);
	if (rc)
		return rc;

	ratbag_profile_set_report_rate_list(profile, kone_rates, ARRAY_LENGTH(kone_rates));
	if (settings[KONE_RATE] < ARRAY_LENGTH(kone_rates))
		profile->hz = kone_rates[settings[KONE_RATE]];
	profile->angle_snapping = settings[KONE_ANGLE_SNAPPING] != 0;

	kone_read_resolutions(profile, settings);
	kone_read_led(profile, settings);
	kone_read_buttons(profile, buttons);

	return 0;
}

static int
kone_probe(struct ratbag_device *device)
{
	struct ratbag_profile *profile;
	struct kone_data *data;
	uint8_t state[KONE_PAYLOAD_MAX];
	int rc;

	rc = ratbag_open_hidraw(device);
	if (rc)
		return rc;

	/* of the receiver's interfaces, the one with the event report takes settings */
	if (!ratbag_hidraw_has_report(device, KONE_REPORT_ID) ||
	    !ratbag_hidraw_has_report(device, 0x09)) {
		ratbag_close_hidraw(device);
		return -ENODEV;
	}

	kone_lock(device, true);

	for (int attempt = 0; attempt < 4; attempt++) {
		rc = kone_ask(device, KONE_CMD_PROFILE, state);
		if (rc >= 2 && state[1] >= 1 && state[1] <= KONE_PROFILE_MAX && state[0] < state[1])
			break;
		rc = -ENODEV;
	}
	if (rc < 0) {
		log_info(device->ratbag, "%s: no answer, the mouse may be asleep\n", device->name);
		goto err;
	}

	data = zalloc(sizeof(*data));
	data->num_profiles = state[1];
	ratbag_set_drv_data(device, data);
	ratbag_device_init_profiles(device, data->num_profiles, KONE_NUM_DPI,
				    KONE_NUM_BUTTONS, KONE_NUM_LED);

	ratbag_device_for_each_profile(device, profile) {
		rc = kone_read_profile(profile);
		if (rc) {
			log_error(device->ratbag, "%s: profile %d cannot be read: %s\n",
				  device->name, profile->index, strerror(-rc));
			free(data);
			ratbag_set_drv_data(device, NULL);
			rc = -ENODEV;
			goto err;
		}
		profile->is_active = profile->index == state[0];
	}

	kone_lock(device, false);
	return 0;

err:
	kone_lock(device, false);
	ratbag_close_hidraw(device);
	return rc;
}

static void
kone_remove(struct ratbag_device *device)
{
	ratbag_close_hidraw(device);
	free(ratbag_get_drv_data(device));
}

static void
kone_fill_settings(struct ratbag_profile *profile, uint8_t *settings)
{
	struct ratbag_resolution *resolution;
	struct ratbag_led *led;

	if (profile->rate_dirty) {
		for (size_t i = 0; i < ARRAY_LENGTH(kone_rates); i++) {
			if (kone_rates[i] == profile->hz)
				settings[KONE_RATE] = i;
		}
	}

	if (profile->angle_snapping_dirty)
		settings[KONE_ANGLE_SNAPPING] = profile->angle_snapping ? 1 : 0;

	ratbag_profile_for_each_resolution(profile, resolution) {
		if (!resolution->dirty)
			continue;

		set_unaligned_le_u16(&settings[KONE_DPI + 2 * resolution->index], resolution->dpi_x);
		if (resolution->is_disabled)
			settings[KONE_DPI_MASK] &= ~(1 << resolution->index);
		else
			settings[KONE_DPI_MASK] |= 1 << resolution->index;
		if (resolution->is_active)
			settings[KONE_DPI_ACTIVE] = resolution->index;
	}

	ratbag_profile_for_each_led(profile, led) {
		uint8_t *zone = &settings[KONE_ZONES];

		if (!led->dirty)
			continue;

		switch (led->mode) {
		case RATBAG_LED_OFF:
			settings[KONE_EFFECT] = KONE_EFFECT_OFF;
			break;
		case RATBAG_LED_CYCLE:
			settings[KONE_EFFECT] = KONE_EFFECT_WAVE;
			break;
		case RATBAG_LED_BREATHING:
			settings[KONE_EFFECT] = KONE_EFFECT_BREATHING;
			break;
		case RATBAG_LED_ON:
			settings[KONE_EFFECT] = KONE_EFFECT_ON;
			break;
		}

		settings[KONE_BRIGHTNESS] = min(led->brightness, 255U);

		/* one color for all zones, and only if it was changed */
		if (zone[2] != led->color.red || zone[3] != led->color.green || zone[4] != led->color.blue) {
			for (size_t i = 0; i < KONE_COLORED_ZONES; i++, zone += 5) {
				zone[1] = 0xff;
				zone[2] = led->color.red;
				zone[3] = led->color.green;
				zone[4] = led->color.blue;
			}
		}
	}
}

static int
kone_fill_buttons(struct ratbag_profile *profile, uint8_t *buttons)
{
	struct ratbag_button *button;

	ratbag_profile_for_each_button(profile, button) {
		uint8_t *record = &buttons[3 + 4 * button->index];
		bool found = false;

		if (!button->dirty)
			continue;

		for (size_t i = 0; i < ARRAY_LENGTH(kone_actions) && !found; i++) {
			if (!ratbag_button_action_match(&kone_actions[i].action, &button->action))
				continue;

			set_unaligned_le_u16(&record[0], 0);
			set_unaligned_le_u16(&record[2], kone_actions[i].code);
			found = true;
		}

		if (!found && button->action.type == RATBAG_BUTTON_ACTION_TYPE_KEY) {
			const uint8_t usage = ratbag_hidraw_get_keyboard_usage_from_keycode(
				profile->device, button->action.action.key);

			if (usage) {
				record[0] = 0;
				record[1] = usage;
				set_unaligned_le_u16(&record[2], KONE_ACTION_HOTKEY);
				found = true;
			}
		}

		if (!found) {
			log_error(profile->device->ratbag, "%s: button %d cannot do that\n",
				  profile->device->name, button->index);
			return -EINVAL;
		}
	}

	return 0;
}

static int
kone_commit(struct ratbag_device *device)
{
	struct kone_data *data = ratbag_get_drv_data(device);
	struct ratbag_profile *profile;
	int rc = 0;

	kone_lock(device, true);

	ratbag_device_for_each_profile(device, profile) {
		uint8_t settings[KONE_SETTINGS_SIZE], buttons[KONE_BUTTONS_SIZE];

		if (!profile->dirty)
			continue;

		memcpy(settings, data->settings[profile->index], sizeof(settings));
		memcpy(buttons, data->buttons[profile->index], sizeof(buttons));
		kone_fill_settings(profile, settings);
		rc = kone_fill_buttons(profile, buttons);

		if (!rc)
			rc = kone_write_record(device, KONE_CMD_SETTINGS, profile->index,
					       data->settings[profile->index], settings, sizeof(settings));
		if (!rc)
			rc = kone_write_record(device, KONE_CMD_BUTTONS, profile->index,
					       data->buttons[profile->index], buttons, sizeof(buttons));
		if (rc)
			break;
	}

	kone_lock(device, false);
	return rc;
}

static int
kone_set_active_profile(struct ratbag_device *device, unsigned int index)
{
	struct kone_data *data = ratbag_get_drv_data(device);
	const uint8_t state[] = { index, data->num_profiles };
	uint8_t now[KONE_PAYLOAD_MAX];
	int rc = -EIO;

	if (index >= data->num_profiles)
		return -EINVAL;

	kone_lock(device, true);
	for (int attempt = 0; attempt < 3; attempt++) {
		rc = kone_send(device, KONE_CMD_PROFILE, KONE_OP_WRITE, state, sizeof(state));
		msleep(120);
		if (!rc)
			rc = kone_ask(device, KONE_CMD_PROFILE, now);
		if (rc >= 2 && now[0] == index) {
			rc = 0;
			break;
		}
		rc = -EIO;
	}
	kone_lock(device, false);

	return rc;
}

struct ratbag_driver roccat_kone_xp_air_driver = {
	.name = "Roccat Kone XP Air",
	.id = "roccat-kone-xp-air",
	.probe = kone_probe,
	.remove = kone_remove,
	.commit = kone_commit,
	.set_active_profile = kone_set_active_profile,
};
