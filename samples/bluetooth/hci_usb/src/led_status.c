/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "led_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#define MAX_CONN_SLOTS     4U
#define LED_BLINK_DURATION K_MSEC(25)
#define LED_BLINK_HOLDOFF  K_MSEC(25)

#define L2CAP_HDR_SIZE       4U
#define L2CAP_CID_SIG_ACL    0x0001U
#define L2CAP_CID_SIG_LE     0x0005U
#define L2CAP_CID_SMP        0x0006U

enum blink_state {
	BLINK_IDLE,
	BLINK_OFF,
	BLINK_HOLDOFF,
};

struct conn_led_slot {
	const struct gpio_dt_spec led;
	struct k_work_delayable blink_work;
	uint16_t handle;
	enum blink_state blink_state;
	bool active;
};

static struct conn_led_slot conn_slots[MAX_CONN_SLOTS] = {
	{ .led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led0), gpios, {0}) },
	{ .led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led1), gpios, {0}) },
	{ .led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led2), gpios, {0}) },
	{ .led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led3), gpios, {0}) },
};

static struct k_spinlock slots_lock;

static void slot_set_led(const struct conn_led_slot *slot, int value)
{
	if (slot->led.port != NULL) {
		(void)gpio_pin_set_dt(&slot->led, value);
	}
}

static void blink_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct conn_led_slot *slot = CONTAINER_OF(dwork, struct conn_led_slot, blink_work);
	k_spinlock_key_t key = k_spin_lock(&slots_lock);

	if (!slot->active) {
		slot->blink_state = BLINK_IDLE;
		k_spin_unlock(&slots_lock, key);
		return;
	}

	if (slot->blink_state == BLINK_OFF) {
		slot_set_led(slot, 1);
		slot->blink_state = BLINK_HOLDOFF;
		(void)k_work_reschedule(&slot->blink_work, LED_BLINK_HOLDOFF);
	} else {
		slot->blink_state = BLINK_IDLE;
	}

	k_spin_unlock(&slots_lock, key);
}

static void on_conn_complete(uint16_t handle)
{
	k_spinlock_key_t key = k_spin_lock(&slots_lock);

	for (size_t i = 0U; i < ARRAY_SIZE(conn_slots); i++) {
		if (conn_slots[i].active && conn_slots[i].handle == handle) {
			k_spin_unlock(&slots_lock, key);
			return;
		}
	}

	for (size_t i = 0U; i < ARRAY_SIZE(conn_slots); i++) {
		if (!conn_slots[i].active) {
			conn_slots[i].active = true;
			conn_slots[i].handle = handle;
			conn_slots[i].blink_state = BLINK_IDLE;
			slot_set_led(&conn_slots[i], 1);
			break;
		}
	}

	k_spin_unlock(&slots_lock, key);
}

static void on_disconn_complete(uint16_t handle)
{
	k_spinlock_key_t key = k_spin_lock(&slots_lock);

	for (size_t i = 0U; i < ARRAY_SIZE(conn_slots); i++) {
		if (conn_slots[i].active && conn_slots[i].handle == handle) {
			conn_slots[i].active = false;
			conn_slots[i].blink_state = BLINK_IDLE;
			(void)k_work_cancel_delayable(&conn_slots[i].blink_work);
			slot_set_led(&conn_slots[i], 0);
			break;
		}
	}

	k_spin_unlock(&slots_lock, key);
}

static void on_acl_data(const uint8_t *data, size_t len)
{
	const struct bt_hci_acl_hdr *hdr;
	uint16_t handle_flags;
	uint16_t payload_len;
	uint16_t handle;
	uint8_t pb;
	k_spinlock_key_t key;

	if (len < sizeof(*hdr)) {
		return;
	}

	hdr = (const struct bt_hci_acl_hdr *)data;
	handle_flags = sys_le16_to_cpu(hdr->handle);
	payload_len = sys_le16_to_cpu(hdr->len);
	if (payload_len == 0U) {
		return;
	}

	pb = bt_acl_flags_pb(bt_acl_flags(handle_flags));
	if (pb != BT_ACL_START_NO_FLUSH && pb != BT_ACL_START) {
		return;
	}

	/* Filter out L2CAP signaling and SMP so only application/ATT data blinks. */
	if (len >= (sizeof(*hdr) + L2CAP_HDR_SIZE)) {
		uint16_t cid = sys_get_le16(data + sizeof(*hdr) + sizeof(uint16_t));

		if (cid == L2CAP_CID_SIG_ACL || cid == L2CAP_CID_SIG_LE || cid == L2CAP_CID_SMP) {
			return;
		}
	}

	handle = bt_acl_handle(handle_flags);
	key = k_spin_lock(&slots_lock);

	for (size_t i = 0U; i < ARRAY_SIZE(conn_slots); i++) {
		if (conn_slots[i].active && conn_slots[i].handle == handle) {
			if (conn_slots[i].blink_state == BLINK_IDLE) {
				conn_slots[i].blink_state = BLINK_OFF;
				slot_set_led(&conn_slots[i], 0);
				(void)k_work_reschedule(&conn_slots[i].blink_work,
							LED_BLINK_DURATION);
			}
			break;
		}
	}

	k_spin_unlock(&slots_lock, key);
}

static void handle_le_meta_event(const uint8_t *data, size_t len)
{
	const struct bt_hci_evt_le_meta_event *meta;
	const uint8_t *sub_data;
	size_t sub_len;

	if (len < sizeof(*meta)) {
		return;
	}

	meta = (const struct bt_hci_evt_le_meta_event *)data;
	sub_data = meta->data;
	sub_len = len - sizeof(*meta);

	switch (meta->subevent) {
	case BT_HCI_EVT_LE_CONN_COMPLETE: {
		const struct bt_hci_evt_le_conn_complete *evt;

		if (sub_len >= sizeof(*evt)) {
			evt = (const struct bt_hci_evt_le_conn_complete *)sub_data;
			if (evt->status == 0U) {
				on_conn_complete(sys_le16_to_cpu(evt->handle));
			}
		}
		break;
	}
	case BT_HCI_EVT_LE_ENH_CONN_COMPLETE: {
		const struct bt_hci_evt_le_enh_conn_complete *evt;

		if (sub_len >= sizeof(*evt)) {
			evt = (const struct bt_hci_evt_le_enh_conn_complete *)sub_data;
			if (evt->status == 0U) {
				on_conn_complete(sys_le16_to_cpu(evt->handle));
			}
		}
		break;
	}
	case BT_HCI_EVT_LE_ENH_CONN_COMPLETE_V2: {
		const struct bt_hci_evt_le_enh_conn_complete_v2 *evt;

		if (sub_len >= sizeof(*evt)) {
			evt = (const struct bt_hci_evt_le_enh_conn_complete_v2 *)sub_data;
			if (evt->status == 0U) {
				on_conn_complete(sys_le16_to_cpu(evt->handle));
			}
		}
		break;
	}
	default:
		break;
	}
}

static void handle_hci_event(const uint8_t *data, size_t len)
{
	const struct bt_hci_evt_hdr *hdr;
	const uint8_t *evt_data;
	size_t evt_len;

	if (len < sizeof(*hdr)) {
		return;
	}

	hdr = (const struct bt_hci_evt_hdr *)data;
	evt_data = hdr->data;
	evt_len = len - sizeof(*hdr);

	switch (hdr->evt) {
	case BT_HCI_EVT_DISCONN_COMPLETE: {
		const struct bt_hci_evt_disconn_complete *evt;

		if (evt_len >= sizeof(*evt)) {
			evt = (const struct bt_hci_evt_disconn_complete *)evt_data;
			if (evt->status == 0U) {
				on_disconn_complete(sys_le16_to_cpu(evt->handle));
			}
		}
		break;
	}
	case BT_HCI_EVT_LE_META_EVENT:
		handle_le_meta_event(evt_data, evt_len);
		break;
	default:
		break;
	}
}

static void hci_recv_cb(const struct device *dev, const struct net_buf *buf)
{
	ARG_UNUSED(dev);

	if (buf->len < 1U) {
		return;
	}

	switch (buf->data[0]) {
	case BT_HCI_H4_EVT:
		handle_hci_event(buf->data + 1U, buf->len - 1U);
		break;
	case BT_HCI_H4_ACL:
		on_acl_data(buf->data + 1U, buf->len - 1U);
		break;
	default:
		break;
	}
}

static void hci_send_cb(const struct device *dev, const struct net_buf *buf)
{
	ARG_UNUSED(dev);

	if (buf->len < 1U) {
		return;
	}

	if (buf->data[0] == BT_HCI_H4_ACL) {
		on_acl_data(buf->data + 1U, buf->len - 1U);
	}
}

BT_HCI_CB_DEFINE(led_status) = {
	.recv = hci_recv_cb,
	.send = hci_send_cb,
};

int hci_usb_led_status_init(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(conn_slots); i++) {
		if (conn_slots[i].led.port != NULL && gpio_is_ready_dt(&conn_slots[i].led)) {
			int err = gpio_pin_configure_dt(&conn_slots[i].led, GPIO_OUTPUT_INACTIVE);

			if (err != 0) {
				return err;
			}
		}
		k_work_init_delayable(&conn_slots[i].blink_work, blink_work_handler);
	}

	return 0;
}
