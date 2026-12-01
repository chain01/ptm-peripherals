#ifndef PTM_USB_H
#define PTM_USB_H

#include <stdbool.h>
#include <stdint.h>

#define USB_FAST __attribute__((section(".l1_ret_text_ptm_usb"), optimize("O3")))
/* SYNC, PID, eight payload bytes, CRC16, worst-case stuffing and EOP. */
struct usb_wave {
    uint8_t count;
    uint32_t pairs[8];
};

enum { USB_SE0, USB_K, USB_J, USB_SE1 };
enum {
    PID_OUT = 0xe1, PID_IN = 0x69, PID_SETUP = 0x2d,
    PID_DATA0 = 0xc3, PID_DATA1 = 0x4b, PID_ACK = 0xd2,
    PID_NAK = 0x5a, PID_STALL = 0x1e
};

extern uint16_t usb_crc16_table[256];
static inline uint16_t usb_crc_byte(uint16_t crc, uint8_t byte)
{
    return (crc >> 8) ^ usb_crc16_table[(crc ^ byte) & 255];
}

bool usb_phy_init(void);
bool usb_phy_send(const struct usb_wave *wave);
void usb_phy_status(void);
void usb_status_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
void usb_phy_run(void);
void usb_phy_reconnect(void);
void usb_device_reset(void);
void usb_device_drop_packet(void);
struct usb_in_choice {
    const struct usb_wave *wave;
    uint16_t token;
    uint8_t ack;
};
void usb_device_in_choices(struct usb_in_choice choices[2]);
const struct usb_wave *usb_device_other_in(uint16_t field);
void usb_device_in_sent(unsigned ack, bool sent);
const struct usb_wave *usb_device_out_response(unsigned pid);
void usb_device_out_sent(unsigned pid, const uint8_t *payload, bool crc_ok, bool sent);
void usb_device_packet(const uint8_t *packet, unsigned length, bool data_crc_ok);

#endif
