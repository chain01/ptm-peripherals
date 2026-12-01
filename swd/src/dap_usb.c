#include "DAP_config.h"
#include "DAP.h"
#include "dap_packet.h"
#include "swd_bench.h"
#include <rthw.h>
#include "usbd_core.h"
#include <string.h>

#define EP_OUT 0x02
#define EP_IN  0x85
#define BULK_MPS 64U    /* Full-Speed transactions carry parts of a logical DAP packet. */
#define MS_VENDOR_CODE 0x20

/* Development VID/PID used by the SiFli device examples. Both the product
 * and the interface name contain CMSIS-DAP for host-side probe discovery. */
static const uint8_t device_desc[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_1, 0, 0, 0, 0x38f4, 0xffff, 0x0100, 1)
};
static const uint8_t config_desc[] = {
    USB_CONFIG_DESCRIPTOR_INIT(32, 1, 1, USB_CONFIG_BUS_POWERED, 100),
    USB_INTERFACE_DESCRIPTOR_INIT(0, 0, 2, 0xff, 0, 0, 4),
    USB_ENDPOINT_DESCRIPTOR_INIT(EP_OUT, 2, BULK_MPS, 0),
    USB_ENDPOINT_DESCRIPTOR_INIT(EP_IN, 2, BULK_MPS, 0)
};
/* Microsoft OS 2.0 descriptor for a single WinUSB function, with Arm's
 * CMSIS-DAP v2 DeviceInterfaceGUIDs property (UTF-16LE REG_MULTI_SZ). */
static const struct __attribute__((packed)) {
    uint16_t header_len, set_type;
    uint32_t windows_version;
    uint16_t total_len, id_len, id_type;
    char compatible[8], subcompatible[8];
    uint16_t prop_len, prop_type, data_type, name_len;
    uint16_t name[21], value_len, value[40];
} ms_set = {
    10, 0, 0x06030000, sizeof(ms_set), 20, 3, "WINUSB", "",
    132, 4, 7, 42, u"DeviceInterfaceGUIDs", 80, u"{CDB3B5AD-293B-4663-AA36-1AAE46463776}\0"
};
_Static_assert(sizeof(ms_set) == 162, "WinUSB descriptor length");
static const uint8_t bos[] = {
    USB_BOS_HEADER_DESCRIPTOR_INIT(5 + USB_BOS_CAP_PLATFORM_WINUSB_DESCRIPTOR_LEN, 1),
    USB_BOS_CAP_PLATFORM_WINUSB_DESCRIPTOR_INIT(MS_VENDOR_CODE, sizeof(ms_set))
};
static const struct usb_msosv2_descriptor ms_os = {
    .vendor_code = MS_VENDOR_CODE, .compat_id = (const uint8_t *)&ms_set, .compat_id_len = sizeof(ms_set)
};
static const struct usb_bos_descriptor bos_desc = { .string = bos, .string_len = sizeof(bos) };
static const char serial[] = "SF57PTM0001"; /* Development probe serial for this 57LCD. */
static const char *const strings[] = {
    (const char[]){0x09, 0x04}, "SiFli", "SF32LB57 PTM CMSIS-DAP", serial, "CMSIS-DAP v2"
};
static const uint8_t *device_cb(uint8_t speed) { return device_desc; }
static const uint8_t *config_cb(uint8_t speed) { return config_desc; }
static const char *string_cb(uint8_t speed, uint8_t index)
{
    return index < sizeof(strings) / sizeof(strings[0]) ? strings[index] : NULL;
}
static const struct usb_descriptor descriptors = {
    .device_descriptor_callback = device_cb, .config_descriptor_callback = config_cb,
    .string_descriptor_callback = string_cb, .msosv2_descriptor = &ms_os, .bos_descriptor = &bos_desc
};

static struct usbd_interface intf;
struct dap_packet {
    USB_MEM_ALIGNX uint8_t data[DAP_PACKET_SIZE];
    uint32_t len;
};
static struct dap_packet rx[DAP_PACKET_COUNT], tx[DAP_PACKET_COUNT];
static struct rt_event wake;
/* The ISR produces requests and consumes responses. The worker does the reverse.
 * Both indices may wrap; a slot stays owned until the whole transfer completes. */
static volatile unsigned rx_put, rx_get, tx_put, tx_get, generation;
static volatile bool configured, rx_active, tx_active, tx_zlp;
static bool worker_ready;
static uint32_t bench_hz;
static unsigned bench_passes;  /* Nonzero while queued or running. */
_Static_assert((DAP_PACKET_COUNT & (DAP_PACKET_COUNT - 1U)) == 0, "ring size must be a power of two");

/* Called from the USB ISR or under the worker's interrupt lock. */
static void arm_out(void)
{
    if (!configured || rx_active || rx_put - rx_get == DAP_PACKET_COUNT) return;
    rx_active = true;
    if (usbd_ep_start_read(0, EP_OUT, rx[rx_put % DAP_PACKET_COUNT].data, DAP_PACKET_SIZE))
        rx_active = false;
}

static void arm_in(void)
{
    if (!configured || tx_active || tx_get == tx_put) return;
    struct dap_packet *packet = &tx[tx_get % DAP_PACKET_COUNT];
    tx_active = true;
    if (usbd_ep_start_write(0, EP_IN, packet->data, tx_zlp ? 0 : packet->len))
        tx_active = false;
}

static void usb_event(uint8_t bus, uint8_t event)
{
    switch (event) {
    case USBD_EVENT_RESET:
    case USBD_EVENT_DISCONNECTED:
    case USBD_EVENT_CONFIGURED:
        configured = event == USBD_EVENT_CONFIGURED;
        ++generation;
        rx_get = rx_put = tx_get = tx_put = 0;
        rx_active = tx_active = tx_zlp = false;
        DAP_TransferAbort = 1;
        if (configured) arm_out();
        rt_event_send(&wake, 1);
        break;
    default: break;
    }
}

static void on_out(uint8_t bus, uint8_t ep, uint32_t len)
{
    if (!configured || !rx_active) return;
    rx_active = false;
    struct dap_packet *packet = &rx[rx_put % DAP_PACKET_COUNT];
    if (len && len <= DAP_PACKET_SIZE) {
        if (packet->data[0] == ID_DAP_TransferAbort) {
            DAP_TransferAbort = 1; /* Asynchronous; no response. */
        } else {
            packet->len = len;
            ++rx_put;
        }
    }
    arm_out();
    rt_event_send(&wake, 1);
}

static void on_in(uint8_t bus, uint8_t ep, uint32_t len)
{
    if (!configured || !tx_active) return;
    tx_active = false;
    /* A short logical response ending on a full USB transaction needs a ZLP.
     * Hold the slot until the delimiter reaches the host. */
    tx_zlp = len && len < DAP_PACKET_SIZE && len % BULK_MPS == 0;
    if (!tx_zlp) ++tx_get;
    arm_in();
    rt_event_send(&wake, 1);
}

static struct usbd_endpoint out_ep = { .ep_addr = EP_OUT, .ep_cb = on_out };
static struct usbd_endpoint in_ep  = { .ep_addr = EP_IN,  .ep_cb = on_in };

bool swd_bench_submit(uint32_t hz, unsigned passes)
{
    rt_base_t key = rt_hw_interrupt_disable();
    bool accepted = worker_ready && !bench_passes;
    if (accepted) {
        bench_hz = hz;
        bench_passes = passes;
    }
    rt_hw_interrupt_enable(key);
    if (accepted) rt_event_send(&wake, 1);
    return accepted;
}

void dap_usb_run(void)
{
    static uint8_t command[DAP_PACKET_SIZE]; /* Isolate the active request across bus resets. */
    rt_event_init(&wake, "dapusb", RT_IPC_FLAG_FIFO);
    usbd_desc_register(0, &descriptors);
    usbd_add_interface(0, &intf);
    usbd_add_endpoint(0, &out_ep);
    usbd_add_endpoint(0, &in_ep);
    if (usbd_initialize(0, (uintptr_t)USBC_BASE, usb_event)) {
        rt_kprintf("CMSIS-DAP: USB init failed, UART benchmark available\n");
    } else {
        rt_kprintf("CMSIS-DAP v2 bulk ready, serial %s\n", serial);
    }
    worker_ready = true;

    unsigned seen = (unsigned)-1;
    for (;;) {
        rt_base_t key = rt_hw_interrupt_disable();
        unsigned epoch = generation;
        unsigned local_passes = bench_passes;
        uint32_t local_hz = bench_hz;
        unsigned n = 0;
        struct dap_packet *response = &tx[tx_put % DAP_PACKET_COUNT];
        if (configured && rx_get != rx_put && tx_put - tx_get < DAP_PACKET_COUNT) {
            struct dap_packet *request = &rx[rx_get % DAP_PACKET_COUNT];
            n = request->len;
            memcpy(command, request->data, n);
            ++rx_get;
        }
        arm_out();
        arm_in();
        rt_hw_interrupt_enable(key);
        if (epoch != seen) {
            PORT_OFF();
            DAP_Setup();
            ptm_swd_clock(DAP_DEFAULT_SWJ_CLOCK);
            seen = epoch;
        }
        if (n) {
            size_t bytes = dap_process_packet(command, n, response->data);
            key = rt_hw_interrupt_disable();
            if (configured && generation == epoch) {
                response->len = bytes;
                ++tx_put;
                arm_in();
            }
            rt_hw_interrupt_enable(key);
            continue;
        }
        if (local_passes) {
            if (DAP_Data.debug_port == DAP_PORT_DISABLED) {
                DAP_Data_t saved = DAP_Data;
                DAP_Data.swd_conf.turnaround = 1;
                DAP_Data.swd_conf.data_phase = 0;
                DAP_Data.transfer.idle_cycles = 8;
                swd_bench_run(local_hz, local_passes);
                DAP_Data = saved;
            } else {
                rt_kprintf("LOCAL result=BUSY active CMSIS-DAP session\n");
            }
            key = rt_hw_interrupt_disable();
            bench_passes = 0;
            rt_hw_interrupt_enable(key);
            continue;
        }
        rt_uint32_t events;
        rt_err_t event = rt_event_recv(&wake, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                                       rt_tick_from_millisecond(2000), &events);
        if (event == -RT_ETIMEOUT && DAP_Data.debug_port == DAP_PORT_DISABLED) {
            /* One worker owns PTM. Never insert a self-test in a host session. */
            DAP_Data_t saved = DAP_Data;
            DAP_Data.swd_conf.turnaround = 1;
            DAP_Data.swd_conf.data_phase = 0;
            DAP_Data.transfer.idle_cycles = 8;
            air32_probe();
            DAP_Data = saved;
        }
    }
}
