/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef HCI_USB_LED_STATUS_H_
#define HCI_USB_LED_STATUS_H_

#include <zephyr/toolchain.h>

#if defined(CONFIG_HCI_USB_LED_STATUS)
int hci_usb_led_status_init(void);
#else
static inline int hci_usb_led_status_init(void)
{
	return 0;
}
#endif

#endif /* HCI_USB_LED_STATUS_H_ */
