#include <rtthread.h>
#include <rthw.h>
#include <stdlib.h>
#include <string.h>
#include "ptm_usb.h"

/* Boot mouse: buttons, relative X and relative Y. A test report is neutral
 * so plugging in the prototype does not move the pointer or click anything. */
static const uint8_t report_desc[] = {
    0x05,1, 0x09,2, 0xa1,1, 0x09,1, 0xa1,0, 0x05,9, 0x19,1, 0x29,3,
    0x15,0, 0x25,1, 0x95,3, 0x75,1, 0x81,2, 0x95,1, 0x75,5, 0x81,1,
    0x05,1, 0x09,0x30, 0x09,0x31, 0x15,0x81, 0x25,0x7f, 0x75,8,
    0x95,2, 0x81,6, 0xc0,0xc0
};
static const uint8_t device_desc[] = {
    18,1, 0x10,1, 0,0,0,8, 0xf4,0x38, 0xff,0xff, 0,1, 1,2,3,1
};
static const uint8_t config_desc[] = {
    9,2,34,0,1,1,0,0x80,50,
    9,4,0,0,1,3,1,2,0,
    9,0x21,0x11,1,0,1,0x22,sizeof(report_desc),0,
    7,5,0x81,3,8,0,1 /* EP1 IN, eight-byte maximum, poll every full-speed frame */
};
static const uint8_t lang[] = {4,3,0x09,0x04};
static const char *const strings[] = {"SiFli", "SF57 PTM Mouse", "SF57PTMUSB01"};
static const uint8_t neutral[3] = {0,0,0};

uint16_t usb_crc16_table[256];
static uint8_t crc5_table[2048];
/* For each previous wire level and stuffing run, encode one byte in advance. */
static uint32_t wire_byte[12][256];
static struct usb_wave ack, nak, stall, zlp1, mouse[2], ctrl_data;
static uint8_t address, configuration, idle, protocol, ep1_toggle;
static uint16_t ep0_token, ep1_token;
static bool halted;
static unsigned pending_reports;
static rt_tick_t last_report_tick, idle_period, next_idle_period;
static volatile unsigned setup_count, in_count, report_acks, bad_crc;
enum control_stage { STALL_STAGE, DATA_IN, STATUS_OUT, STATUS_IN, DONE };
enum change { NO_CHANGE, ADDRESS, CONFIG, INTERFACE, IDLE, PROTOCOL, HALT, CLEAR_HALT };
static struct {
    enum control_stage stage;
    enum change change;
    uint8_t value, toggle, count;
    bool zlp;
    const uint8_t *source;
    const struct usb_wave *reply;
    unsigned length, sent;
    uint8_t scratch[64];
} ep0;
static unsigned awaiting_ack, token;
enum { ACK_NONE, ACK_EP0, ACK_STATUS, ACK_MOUSE, REJECT_EP0 };

static USB_FAST uint16_t data_crc(const uint8_t *bytes, unsigned length)
{
    uint16_t crc = 0xffff;
    for (unsigned i = 0; i < length; ++i)
        crc = usb_crc_byte(crc, bytes[i]);
    return (uint16_t)~crc;
}

static inline void append_pairs(struct usb_wave *w, uint32_t pairs, unsigned count)
{
    unsigned index = w->count / 16, shift = (w->count % 16) * 2;
    w->pairs[index] |= pairs << shift;
    if (shift + 2*count > 32) w->pairs[index+1] = pairs >> (32-shift);
    w->count += count;
}

static USB_FAST void encode(struct usb_wave *w, const uint8_t *bytes, unsigned n)
{
    memset(w, 0, sizeof(*w));
    unsigned state = 6; /* J with no preceding ones */
    for (unsigned i = 0; i <= n; ++i) {
        uint32_t entry = wire_byte[state][i ? bytes[i - 1] : 0x80];
        append_pairs(w, entry & 0xfffff, (entry >> 20) & 15);
        state = entry >> 24;
    }
    append_pairs(w, USB_J << 4, 3);
}

static USB_FAST void data_wave(struct usb_wave *w, uint8_t pid, const uint8_t *data, unsigned n)
{
    uint8_t packet[11] = {pid};
    if (n) memcpy(packet + 1, data, n);
    uint16_t crc = data_crc(data, n);
    packet[n + 1] = crc;
    packet[n + 2] = crc >> 8;
    encode(w, packet, n + 3);
}

static void init_packets(void)
{
    for (unsigned state = 0; state < 12; ++state) {
        for (unsigned byte = 0; byte < 256; ++byte) {
            unsigned line = state < 6 ? USB_K : USB_J, ones = state % 6;
            unsigned bits = 0;
            uint32_t pairs = 0;
            for (unsigned b = 0; b < 8; ++b) {
                if (byte & (1U << b)) ++ones;
                else { line ^= 3; ones = 0; }
                pairs |= line << (2 * bits++);
                if (ones == 6) {
                    line ^= 3; ones = 0;
                    pairs |= line << (2 * bits++);
                }
            }
            unsigned next = (line == USB_J ? 6 : 0) + ones;
            wire_byte[state][byte] = pairs | (bits << 20) | (next << 24);
        }
    }
    for (unsigned i = 0; i < 256; ++i) {
        unsigned crc = i;
        for (unsigned b = 0; b < 8; ++b) crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
        usb_crc16_table[i] = crc;
    }
    for (unsigned i = 0; i < 2048; ++i) {
        unsigned crc = 31, bits = i;
        for (unsigned b = 0; b < 11; ++b, bits >>= 1)
            crc = (crc >> 1) ^ (((bits ^ crc) & 1) ? 0x14 : 0);
        crc5_table[i] = crc ^ 31;
    }
    encode(&ack, (uint8_t[]){PID_ACK}, 1);
    encode(&nak, (uint8_t[]){PID_NAK}, 1);
    encode(&stall, (uint8_t[]){PID_STALL}, 1);
    data_wave(&zlp1, PID_DATA1, NULL, 0);
    data_wave(&mouse[0], PID_DATA0, neutral, sizeof(neutral));
    data_wave(&mouse[1], PID_DATA1, neutral, sizeof(neutral));
}

static void set_address(uint8_t value)
{
    address = value;
    ep0_token = value | (crc5_table[value] << 11);
    unsigned field = value | (1U << 7);
    ep1_token = field | (crc5_table[field] << 11);
}

USB_FAST void usb_device_drop_packet(void)
{
    token = awaiting_ack = 0;
}

void usb_device_reset(void)
{
    set_address(0);
    configuration = idle = ep1_toggle = 0;
    protocol = 1;
    halted = false;
    pending_reports = 0;
    idle_period = next_idle_period = 0;
    usb_device_drop_packet();
    ep0.stage = DONE;
    ep0.change = NO_CHANGE;
}

static void prepare_chunk(void)
{
    unsigned left = ep0.length - ep0.sent;
    ep0.count = left < 8 ? left : 8;
    if (ep0.source == neutral && !ep0.sent && ep0.count == sizeof(neutral)) {
        ep0.reply = &mouse[ep0.toggle];
        return;
    }
    if (!ep0.count && ep0.toggle) {
        ep0.reply = &zlp1;
        return;
    }
    data_wave(&ctrl_data, ep0.toggle ? PID_DATA1 : PID_DATA0,
              ep0.source + ep0.sent, ep0.count);
    ep0.reply = &ctrl_data;
}

static void control_read(const uint8_t *data, unsigned available, unsigned requested)
{
    ep0.source = data;
    ep0.sent = 0;
    ep0.length = available < requested ? available : requested;
    ep0.zlp = available < requested && (available % 8 == 0);
    ep0.toggle = 1;
    ep0.stage = requested ? DATA_IN : STATUS_IN;
    if (requested) prepare_chunk();
}

static void control_write(enum change action, uint8_t value)
{
    ep0.stage = STATUS_IN;
    ep0.change = action;
    ep0.value = value;
}

static void descriptor(unsigned type, unsigned index, unsigned language, unsigned length)
{
    if (type == 1 && !index) control_read(device_desc, sizeof(device_desc), length);
    else if (type == 2 && !index) control_read(config_desc, sizeof(config_desc), length);
    else if (type == 0x21 && !index) control_read(config_desc + 18, 9, length);
    else if (type == 0x22 && !index) control_read(report_desc, sizeof(report_desc), length);
    else if (type == 3 && !index) control_read(lang, sizeof(lang), length);
    else if (type == 3 && index <= 3 && language == 0x0409) {
        const char *s = strings[index - 1];
        unsigned n = strlen(s);
        ep0.scratch[0] = 2 + n * 2;
        ep0.scratch[1] = 3;
        for (unsigned i = 0; i < n; ++i) {
            ep0.scratch[2 + 2*i] = s[i];
            ep0.scratch[3 + 2*i] = 0;
        }
        control_read(ep0.scratch, 2 + n * 2, length);
    }
}

static void setup_request(const uint8_t *s)
{
    unsigned request = ((unsigned)s[0] << 8) | s[1];
    unsigned value = s[2] | (s[3] << 8), index = s[4] | (s[5] << 8);
    unsigned length = s[6] | (s[7] << 8);
    ++setup_count;
    ep0.stage = STALL_STAGE;
    ep0.change = NO_CHANGE;
    switch (request) {
    case 0x8006:
        if (s[3] <= 3) descriptor(s[3], s[2], index, length);
        break;
    case 0x8106:
        if (!index && (s[3] == 0x21 || s[3] == 0x22)) descriptor(s[3], s[2], 0, length);
        break;
    case 0x0005:
        if (value < 128 && !index && !length && !configuration) control_write(ADDRESS, value);
        break;
    case 0x0009:
        if (value <= 1 && !index && !length) control_write(CONFIG, value);
        break;
    case 0x8008:
        if (!value && !index && length == 1) control_read(&configuration, 1, length);
        break;
    case 0x8000: case 0x8100: case 0x8200:
        if (!value && length == 2 &&
            ((request == 0x8000 && index == 0) ||
             (request == 0x8100 && configuration && index == 0) ||
             (request == 0x8200 && (index == 0 || index == 0x80 ||
                                    (configuration && index == 0x81))))) {
            ep0.scratch[0] = request == 0x8200 && index == 0x81 && halted;
            ep0.scratch[1] = 0;
            control_read(ep0.scratch, 2, length);
        }
        break;
    case 0x0201: case 0x0203:
        if (configuration && index == 0x81 && !value && !length)
            control_write(request == 0x0201 ? CLEAR_HALT : HALT, 0);
        break;
    case 0x810a:
        if (configuration && !value && !index && length == 1) control_read(neutral, 1, 1);
        break;
    case 0x010b:
        if (configuration && !value && !index && !length) control_write(INTERFACE, 0);
        break;
    case 0xa101:
        if (!index && value == 0x0100) control_read(neutral, sizeof(neutral), length);
        break;
    case 0xa102: case 0xa103:
        if (!value && !index && length == 1)
            control_read(request == 0xa102 ? &idle : &protocol, 1, 1);
        break;
    case 0x210a:
        if (!index && !s[2] && !length) control_write(IDLE, s[3]);
        break;
    case 0x210b:
        if (!index && value <= 1 && !length) control_write(PROTOCOL, value);
        break;
    }
}

static void commit_control(void)
{
    switch (ep0.change) {
    case ADDRESS: set_address(ep0.value); break;
    case CONFIG:
        configuration = ep0.value;
        pending_reports = configuration != 0;
        last_report_tick = rt_tick_get();
        idle_period = next_idle_period;
        /* Reinitialise the interrupt endpoint on either SET_CONFIGURATION or
         * SET_INTERFACE, including when the current setting is selected. */
        /* fall through */
    case INTERFACE:
        ep1_toggle = 0;
        halted = false;
        break;
    case IDLE: {
        rt_tick_t elapsed = rt_tick_get() - last_report_tick;
        rt_tick_t guard = rt_tick_from_millisecond(4);
        idle = ep0.value;
        next_idle_period = rt_tick_from_millisecond(idle * 4U);
        /* HID 1.11 7.2.4: preserve the report already due within 4 ms.
         * A shortening outside this interval takes effect from the last ACK. */
        if (!idle_period || (elapsed < idle_period && idle_period - elapsed >= guard))
            idle_period = next_idle_period;
        break;
    }
    case PROTOCOL: protocol = ep0.value; break;
    case HALT: halted = true; break;
    case CLEAR_HALT: halted = false; ep1_toggle = 0; break;
    default: break;
    }
    ep0.change = NO_CHANGE;
    ep0.stage = DONE;
}

static void acknowledged(void)
{
    switch (awaiting_ack) {
    case ACK_MOUSE:
        ep1_toggle ^= 1;
        if (pending_reports) --pending_reports;
        last_report_tick = rt_tick_get();
        idle_period = next_idle_period;
        ++report_acks;
        break;
    case ACK_STATUS: commit_control(); break;
    case ACK_EP0:
        ep0.sent += ep0.count;
        ep0.toggle ^= 1;
        if (ep0.sent < ep0.length || (ep0.count && ep0.zlp)) prepare_chunk();
        else ep0.stage = STATUS_OUT;
        break;
    }
    awaiting_ack = ACK_NONE;
}

USB_FAST void usb_device_in_choices(struct usb_in_choice choices[2])
{
    choices[0].token = ep0_token;
    choices[0].wave = &nak;
    choices[0].ack = ACK_NONE;
    if (ep0.stage == STALL_STAGE) choices[0].wave = &stall;
    if (ep0.stage == STATUS_OUT) { choices[0].wave = &stall; choices[0].ack = REJECT_EP0; }
    if (ep0.stage == DATA_IN) { choices[0].wave = ep0.reply; choices[0].ack = ACK_EP0; }
    if (ep0.stage == STATUS_IN) { choices[0].wave = &zlp1; choices[0].ack = ACK_STATUS; }

    choices[1].token = ep1_token;
    choices[1].ack = ACK_NONE;
    if (!configuration || halted) choices[1].wave = &stall;
    else if (pending_reports || (idle_period && rt_tick_get() - last_report_tick >= idle_period)) {
        choices[1].wave = &mouse[ep1_toggle];
        choices[1].ack = ACK_MOUSE;
    } else choices[1].wave = &nak;
}

USB_FAST const struct usb_wave *usb_device_other_in(uint16_t encoded)
{
    if ((encoded & 127) != address) return NULL;
    if (crc5_table[encoded & 0x7ff] != encoded >> 11) { ++bad_crc; return NULL; }
    return &stall;
}

USB_FAST void usb_device_in_sent(unsigned ack_type, bool sent)
{
    token = 0;
    if (sent && ack_type == REJECT_EP0) ep0.stage = STALL_STAGE;
    awaiting_ack = sent && ack_type != REJECT_EP0 ? ack_type : ACK_NONE;
    ++in_count;
}

USB_FAST const struct usb_wave *usb_device_out_response(unsigned pid)
{
    if (pid == PID_DATA0 && token == PID_SETUP) return &ack;
    if (pid != PID_DATA1 || token != PID_OUT) return NULL;
    if (ep0.stage == STALL_STAGE) return &stall;
    if (ep0.stage == DATA_IN || ep0.stage == STATUS_OUT || ep0.stage == DONE) return &ack;
    return &nak;
}

USB_FAST void usb_device_out_sent(unsigned pid, const uint8_t *payload, bool crc_ok, bool sent)
{
    usb_device_drop_packet();
    if (!crc_ok) { ++bad_crc; return; }
    if (!sent) return;
    if (pid == PID_DATA0) setup_request(payload);
    else if (ep0.stage == DATA_IN || ep0.stage == STATUS_OUT || ep0.stage == DONE) ep0.stage = DONE;
}

static USB_FAST void receive_token(uint8_t pid, uint16_t encoded)
{
    token = awaiting_ack = 0;
    if ((encoded & 127) != address) return;
    unsigned field = encoded & 0x7ff;
    if (crc5_table[field] != (encoded >> 11)) { ++bad_crc; return; }
    unsigned ep = field >> 7;
    if (pid != PID_IN && !ep) token = pid;
}

USB_FAST void usb_device_packet(const uint8_t *p, unsigned n, bool data_crc_ok)
{
    unsigned pid = p[0];
    if (pid == PID_ACK && n == 1) { acknowledged(); return; }
    if (pid == PID_IN || pid == PID_OUT || pid == PID_SETUP) {
        if (n == 3) receive_token(pid, p[1] | ((unsigned)p[2] << 8));
        else token = awaiting_ack = 0;
        return;
    }
    unsigned preceding = token;
    awaiting_ack = ACK_NONE;
    token = 0;
    if (!preceding || (pid != PID_DATA0 && pid != PID_DATA1) || n < 3 || n > 11) return;
    unsigned len = n - 3;
    if (!data_crc_ok) { ++bad_crc; return; }
    if (preceding == PID_SETUP && pid == PID_DATA0 && len == 8) {
        if (usb_phy_send(&ack)) setup_request(p + 1);
    } else if (preceding == PID_OUT) {
        /* The host can terminate a control read early or repeat its zero-length
         * status packet after a missed ACK. A data payload is a protocol error. */
        if (pid == PID_DATA1 && !len &&
            (ep0.stage == DATA_IN || ep0.stage == STATUS_OUT || ep0.stage == DONE)) {
            if (usb_phy_send(&ack)) ep0.stage = DONE;
        } else if (len && (ep0.stage == DATA_IN || ep0.stage == STATUS_OUT)) {
            if (usb_phy_send(&stall)) ep0.stage = STALL_STAGE;
        } else usb_phy_send(ep0.stage == STALL_STAGE ? &stall : &nak);
    }
}

static void usbmouse(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "reconnect")) {
        usb_phy_reconnect();
        return;
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "report")) {
        unsigned long count = 1;
        if (argc == 3) {
            char *end;
            count = strtoul(argv[2], &end, 10);
            if (argv[2][0] < '0' || argv[2][0] > '9' || *end || !count || count > UINT16_MAX) {
                rt_kprintf("report count must be 1..65535\n");
                return;
            }
        }
        rt_base_t state = rt_hw_interrupt_disable();
        bool queued = configuration && count <= UINT16_MAX - pending_reports;
        if (queued) pending_reports += count;
        rt_hw_interrupt_enable(state);
        rt_kprintf(queued ? "report queued\n" : "report unavailable\n");
        return;
    }
    if (argc != 1) { rt_kprintf("usbmouse [report [count]|reconnect]\n"); return; }
    usb_phy_status();
    usb_status_line("USB addr=%u config=%u SETUP=%u IN=%u mouse_ACK=%u bad_CRC=%u\n",
               address, configuration, setup_count, in_count, report_acks, bad_crc);
}
MSH_CMD_EXPORT(usbmouse, GPIO USB mouse status or report or reconnect);

int main(void)
{
    init_packets();
    if (!usb_phy_init()) { rt_kprintf("PTM USB init failed\n"); return -1; }
    rt_kprintf("SF57 PTM HID mouse ready on the native USB connector\n");
    usb_phy_run();
    return 0;
}
