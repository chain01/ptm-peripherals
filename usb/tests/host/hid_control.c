/* Exercise packet retries and exact tick boundaries that a host HID driver
 * cannot select. Use the firmware's state machine with a controllable clock. */
#include <assert.h>
#include "../../src/ptm_usb.h"
#undef USB_FAST
#define USB_FAST
#define main firmware_main
#include "../../src/hid_mouse.c"
#undef main

static rt_tick_t tick;
static const struct usb_wave *last_handshake;
static const uint8_t get_report[] = {0xa1, 1, 0, 1, 0, 0, 3, 0};

rt_tick_t rt_tick_get(void) { return tick; }
bool usb_phy_init(void) { return true; }
bool usb_phy_send(const struct usb_wave *wave)
{
    last_handshake = wave;
    return true;
}
void usb_phy_status(void) {}
void usb_phy_run(void) {}
void usb_phy_reconnect(void) {}
void usb_status_line(const char *format, ...) { (void)format; }

static struct usb_in_choice poll_endpoint(unsigned endpoint)
{
    struct usb_in_choice choices[2];
    usb_device_in_choices(choices);
    return choices[endpoint];
}

static void ack_in(void)
{
    uint8_t pid = PID_ACK;
    usb_device_packet(&pid, 1, true);
}

static void out_token(void)
{
    uint8_t packet[] = {PID_OUT, ep0_token, ep0_token >> 8};
    usb_device_packet(packet, sizeof(packet), true);
}

static void status_out(void)
{
    out_token();
    assert(usb_device_out_response(PID_DATA1) == &ack);
    usb_device_out_sent(PID_DATA1, NULL, true, true);
    assert(ep0.stage == DONE);
}

static void control_retries(void)
{
    setup_request(get_report);
    struct usb_in_choice data = poll_endpoint(0);
    assert(data.wave == &mouse[1]);
    usb_device_in_sent(data.ack, false);
    ack_in();
    assert(ep0.stage == DATA_IN && ep0.sent == 0);
    usb_device_in_sent(data.ack, true);
    assert(poll_endpoint(0).wave == data.wave);
    status_out(); /* Final data reached the host, but its ACK was lost. */
    status_out(); /* The ACK for the status transaction can be lost too. */

    setup_request(get_report);
    usb_device_in_sent(poll_endpoint(0).ack, true);
    ack_in();
    assert(ep0.stage == STATUS_OUT && ep0.sent == 3);
    struct usb_in_choice extra = poll_endpoint(0);
    assert(extra.wave == &stall);
    usb_device_in_sent(extra.ack, false);
    assert(ep0.stage == STATUS_OUT);
    usb_device_in_sent(extra.ack, true);
    assert(ep0.stage == STALL_STAGE);

    setup_request(get_report);
    uint8_t excess_out[] = {PID_DATA1, 0x55, 0, 0};
    out_token();
    usb_device_packet(excess_out, sizeof(excess_out), false);
    assert(!last_handshake && ep0.stage == DATA_IN);
    out_token();
    usb_device_packet(excess_out, sizeof(excess_out), true);
    assert(last_handshake == &stall && ep0.stage == STALL_STAGE);
    setup_request(get_report);
    assert(poll_endpoint(0).wave == data.wave);
}

static void set_idle(uint8_t rate)
{
    uint8_t request[] = {0x21, 10, 0, rate, 0, 0, 0, 0};
    setup_request(request);
    assert(poll_endpoint(0).wave == &zlp1);
    usb_device_in_sent(poll_endpoint(0).ack, true);
    ack_in();
}

static void idle_timing(void)
{
    tick = 100;
    uint8_t config[] = {0, 9, 1, 0, 0, 0, 0, 0};
    setup_request(config);
    usb_device_in_sent(poll_endpoint(0).ack, true);
    assert(!configuration);
    ack_in();
    struct usb_in_choice first = poll_endpoint(1);
    assert(first.wave == &mouse[0]);
    usb_device_in_sent(first.ack, true);
    assert(poll_endpoint(1).wave == first.wave && pending_reports == 1);
    usb_device_in_sent(first.ack, true);
    ack_in();
    assert(!pending_reports && report_acks == 1);

    set_idle(5); /* Old period is 20 ms or ten ticks. */
    tick = 109;
    set_idle(10); /* Two milliseconds remain in the current period. */
    assert(idle == 10 && poll_endpoint(1).wave == &nak);
    tick = 110;
    assert(poll_endpoint(1).wave == &mouse[1]);
    usb_device_in_sent(poll_endpoint(1).ack, true);
    ack_in();
    assert(idle_period == 20 && last_report_tick == 110);
    tick = 118;
    set_idle(3); /* The shortened 12 ms period has already elapsed. */
    assert(poll_endpoint(1).wave == &mouse[0]);
    usb_device_in_sent(poll_endpoint(1).ack, true);
    ack_in();
    tick = 122;
    set_idle(0); /* Exactly 4 ms remain, so the change applies immediately. */
    tick = 200;
    assert(poll_endpoint(1).wave == &nak);
}

int main(void)
{
    init_packets();
    usb_device_reset();
    set_address(3);
    control_retries();
    idle_timing();
    puts("EP0 retries and protocol errors, EP1 toggles and SET_IDLE timing passed.");
    return 0;
}
