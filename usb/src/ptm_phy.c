#include <rtthread.h>
#include <rthw.h>
#include <stdarg.h>
#include "bf0_hal.h"
#include "bf0_hal_pcd.h"
#include "aw9523.h"
#include "bsp_board.h"
#include "ptm_ins.h"
#include "ptm_usb.h"

/* CH0 = K wire (PA36 / D-), CH1 = J wire (PA35 / D+). A full-speed bit is
 * 20 TCM instructions at 240 MHz. PTM handles NRZI, stuffing and the bus turn. */
enum {
    RX_SAMPLE = 7, RX_ONE = 16, RX_STORE = 19, RX_STUFF = 24,
    RX_EOP = 26, RX_NOTIFY = 28, RX_BAD = 29, RX_MUTE = 31,
    RX_IRQ = 1, RESET_IRQ = 1 << 3, TX_ACTIVE = 1 << 4,
    EOP_SEEN = 1 << 5, TX_WINDOW = 1 << 6, BAD_EOP = 1 << 7,
    TX_STARTED = 1 << 8
};
#define GOTO(n,d) PTM_JMP(JMP_TCM0 + (n), PTM_ZERO, JMP_EQ, PTM_ZERO, (d))
#define REPEAT_AT(end0,end1) (PTM_CCR0_REP | ((end0) << PTM_CCR0_END0_Pos) | \
                               ((uint32_t)(end1) << PTM_CCR0_END1_Pos))
#define RUN_RX (PTM_CER_EN0 | PTM_CER_EN2)
#define RESET_CORES (PTM_CER_RST0 | PTM_CER_RST2 | PTM_CER_RST3)

static volatile uint32_t packets, resets, tx_count, tx_aborts, tx_late, rx_overflows;
static volatile bool reconnect_requested;
static unsigned clock_mode, attach_attempts;

/* Only malformed input takes the SRAM path. Discard through two SE0 samples,
 * even when J occurs in the middle of the bad packet. A long K (resume) ends
 * in SE0, too. Core2 qualifies its duration without granting a bad packet TX. */
#define PTM_RODATA __attribute__((section(".l1_ret_rodata_ptm_usb")))
static const uint32_t discard_rx[] PTM_RODATA = {
    PTM_SET(PTM_YH, PTM_ZERO, OP_OR, 0x80ff),
    PTM_SET(PTM_FIFO, PTM_Y, OP_OR, 0), PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, RX_IRQ),
    PTM_SET(PTM_XL, PTM_IN, OP_AND, 3),
    PTM_JMP(-1, PTM_XL, JMP_NEQ, PTM_ZERO, 0),
    PTM_SET(PTM_XL, PTM_IN, OP_AND, 3),
    PTM_JMP(-3, PTM_XL, JMP_NEQ, PTM_ZERO, 0),
    PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, BAD_EOP | EOP_SEEN), GOTO(0, 0)
};
static const uint32_t *const discard_entry PTM_RODATA = discard_rx;

static void program_rx(void)
{
    /* YH=3 provides both the SE1 comparison and the one shifted into YL.
     * The final FIFO word packs the tail bits and remaining count together.
     * All sample-to-sample paths are 20 HCLKs. END0 and END1 return to SOP. */
    static const uint32_t code[] = {
        PTM_WAIT(WAIT_IN1, 1, 0), PTM_WAIT(WAIT_IN1, 0, 4),
        PTM_JMP(JMP_TCM0 + RX_MUTE, PTM_EVT4, JMP_EQEVT, PTM_ALL1, 0),
        PTM_SET(PTM_XH, PTM_ZERO, OP_OR, USB_J),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 15), PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6),
        PTM_SET(PTM_YH, PTM_ZERO, OP_OR, USB_SE1),
        [RX_SAMPLE] = PTM_SET(PTM_XL, PTM_IN, OP_AND, 3),
        PTM_JMP(JMP_TCM0 + RX_EOP, PTM_XL, JMP_EQ, PTM_ZERO, 0),
        PTM_JMP(JMP_TCM0 + RX_BAD, PTM_XL, JMP_EQ, PTM_YH, 0),
        PTM_JMP(JMP_TCM0 + RX_ONE, PTM_XL, JMP_EQ, PTM_XH, 2),
        PTM_SET(PTM_XH, PTM_XL, OP_OR, 0),
        PTM_JMP(JMP_TCM0 + RX_STUFF, PTM_B, JMP_EQ, PTM_ZERO, 0),
        PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6),
        PTM_SET(PTM_YL, PTM_YL, OP_LSR, 1), GOTO(RX_STORE, 0),
        [RX_ONE] = PTM_JMP(JMP_TCM0 + RX_BAD, PTM_B, JMP_EQ, PTM_ZERO, 0),
        PTM_SET(PTM_B, PTM_B, OP_ADD, -1), PTM_SET(PTM_YL, PTM_Y, OP_LSR, 1),
        [RX_STORE] = PTM_JMP(JMP_TCM0 + RX_SAMPLE, PTM_A, JMP_NEQDEC, PTM_ZERO, 10),
        PTM_SET(PTM_FIFO, PTM_YL, OP_OR, 0), PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, RX_IRQ),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 15), GOTO(RX_SAMPLE, 6),
        [RX_STUFF] = PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6), GOTO(RX_SAMPLE, 12),
        [RX_EOP] = PTM_SET(PTM_YH, PTM_A, OP_OR, 0x8000),
        PTM_SET(PTM_FIFO, PTM_Y, OP_OR, 0),
        [RX_NOTIFY] = PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, RX_IRQ | EOP_SEEN),
        [RX_BAD] = PTM_LDM(PTM_X, 0), PTM_JMP(JMP_X, PTM_ZERO, JMP_EQ, PTM_ZERO, 0),
        [RX_MUTE] = PTM_WAIT(WAIT_EVT4, 0, 0)
    };
    _Static_assert(sizeof(code) / sizeof(*code) == 32, "RX owns TCM banks 0 and 1");
    volatile uint32_t *tcm = PTM1_CORE0_TCM;
    for (unsigned i = 0; i < sizeof(code) / sizeof(*code); ++i) tcm[i] = code[i];
    tcm[RX_BAD] = PTM_LDM(PTM_X, (uintptr_t)&discard_entry);
}

static void program_turnaround(void)
{
    /* Core2 advances the EOP number in B2 even when the CPU is masked. From
     * SE0 release to J it delays the opening, then polls D+ for a new SOP and
     * closes by the FS device's 6.5-bit deadline. Only sustained SE0 resets. */
    static const uint32_t code[] = {
        PTM_WAIT(WAIT_EVT5, 1, 0), PTM_SET(PTM_EVTC, PTM_ZERO, OP_OR, EOP_SEEN),
        PTM_SET(PTM_B, PTM_B, OP_ADD, 1), PTM_SET(PTM_A, PTM_ZERO, OP_OR, 639),
        PTM_SET(PTM_X, PTM_IN, OP_AND, 3),
        PTM_JMP(JMP_TCM9, PTM_X, JMP_NEQ, PTM_ZERO, 32),
        PTM_JMP(JMP_TCM4, PTM_A, JMP_NEQDEC, PTM_ZERO, 0),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, RESET_IRQ), PTM_WAIT(WAIT_IN1, 1, 0),
        PTM_JMP(JMP_TCM15, PTM_X, JMP_NEQ, PTM_Y, 0),
        PTM_JMP(JMP_TCM15, PTM_EVT7, JMP_EQEVT, PTM_ALL1, 0),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 37),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, TX_WINDOW),
        PTM_JMP(JMP_TCM15, PTM_IN1, JMP_EQCH, PTM_ZERO, 0),
        PTM_JMP(JMP_TCM13, PTM_A, JMP_NEQDEC, PTM_ZERO, 0),
        PTM_SET(PTM_EVTC, PTM_ZERO, OP_OR, TX_WINDOW | BAD_EOP)
    };
    _Static_assert(sizeof(code) / sizeof(*code) == 16, "turnaround owns TCM bank 2");
    volatile uint32_t *tcm = PTM1_CORE2_TCM;
    for (unsigned i = 0; i < sizeof(code) / sizeof(*code); ++i) tcm[i] = code[i];
}

static void program_tx(void)
{
    /* The CPU supplies A3=count-1, B3=expected EOP, then the symbol words.
     * Check both the EOP number and the open window just before driving.
     * A rejected burst stays parked at 15 until the CPU flushes its FIFO. */
    static const uint32_t code[] = {
        PTM_SET(PTM_X, PTM_FIFO, OP_OR, 0), PTM_WAIT(WAIT_EVT6, 1, 0),
        PTM_LDM(PTM_Y, (uintptr_t)&hwp_ptm1->B2),
        PTM_JMP(JMP_TCM15, PTM_B, JMP_NEQ, PTM_YL, 0),
        PTM_JMP(JMP_TCM15, PTM_EVT6, JMP_EQEVT, PTM_ZERO, 0),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, TX_ACTIVE | TX_STARTED),
        PTM_SET(PTM_B, PTM_ZERO, OP_OR, 15),
        PTM_IO(IO_PUSH2, IO_NOP, IO_NOP, 13),
        PTM_JMP(JMP_TCM13, PTM_A, JMP_EQ, PTM_ZERO, 5),
        PTM_SET(PTM_A, PTM_A, OP_ADD, -1),
        PTM_JMP(JMP_TCM7, PTM_B, JMP_NEQDEC, PTM_ZERO, 3),
        PTM_SET(PTM_X, PTM_FIFO, OP_OR, 0), GOTO(6, 0),
        PTM_SET(PTM_OEREV, PTM_ZERO, OP_OR, 3),
        PTM_SET(PTM_EVTC, PTM_ZERO, OP_OR, TX_ACTIVE),
        PTM_WAIT(0, 1, 0)
    };
    _Static_assert(sizeof(code) / sizeof(*code) == 16, "TX owns TCM bank 3");
    volatile uint32_t *tcm = PTM1_CORE3_TCM;
    for (unsigned i = 0; i < sizeof(code) / sizeof(*code); ++i) tcm[i] = code[i];
}

static void reset_tx(void)
{
    PTM_TypeDef *p = hwp_ptm1;
    p->CER = RUN_RX | PTM_CER_RST3;
    p->DOECR = 3;
    p->ISR = TX_ACTIVE | TX_STARTED;
    p->CCR3 = REPEAT_AT(14, 0);
    p->ICR3 = 0;
    p->OCR3 = PTM_OCR0_OFIFO | PTM_OCR0_ORSH | PTM_OCR0_OBLOCK;
    p->CER = RUN_RX | PTM_CER_EN3;
}

static uint16_t rx_words[7];
static unsigned word_count;
static bool data_packet;
static uint16_t rx_crc;

static inline bool read_rx_word(uint32_t *word)
{
    PTM_TypeDef *p = hwp_ptm1;
    uint32_t start = DWT->CYCCNT;
    for (;;) {
        unsigned status = p->ICR0;
        if (status & PTM_ICR0_IOF) return false;
        if (!(status & PTM_ICR0_IEMPTY)) {
            *word = p->IFIFO0;
            return true;
        }
        /* Allow for stuffing and the CPU/PTM FIFO access latency. */
        if (DWT->CYCCNT - start > 530U) return false;
    }
}

static inline bool whole_word_tail(uint32_t marker)
{
    unsigned remaining = (marker >> 16) & 0x7fff;
    return remaining == 15 || (remaining >= 9 && remaining < 15 &&
                               ((uint16_t)~marker >> (remaining + 1)) == 0);
}

static USB_FAST bool transmit_words(const struct usb_wave *wave)
{
    PTM_TypeDef *p = hwp_ptm1;
    /* The first FIFO write starts Core3. TX_STARTED acknowledges its final
     * on-core checks; a parked or expired request is flushed before returning. */
    unsigned words = (wave->count + 15U) / 16U;
    unsigned i = 1;
    for (; i < words && i < 4; ++i) p->OFIFO3 = wave->pairs[i];
    uint32_t start = DWT->CYCCNT;
    while (!(p->ISR & TX_STARTED)) {
        if (DWT->CYCCNT - start > 360U) {
            ++tx_late;
            reset_tx();
            return false;
        }
    }
    p->ISR = TX_STARTED;
    for (; i < words; ++i) {
        while (p->OCR3 & PTM_OCR0_OFULL) {
            if (DWT->CYCCNT - start > 3600U) {
                ++tx_aborts;
                reset_tx();
                return false;
            }
        }
        p->OFIFO3 = wave->pairs[i];
    }
    ++tx_count;
    return true;
}

USB_FAST bool usb_phy_send(const struct usb_wave *wave)
{
    PTM_TypeDef *p = hwp_ptm1;
    unsigned epoch = p->B2;
    if (!wave->count || wave->count > 116) return false;
    if ((p->ICR0 & (PTM_ICR0_IEMPTY | PTM_ICR0_IOF)) != PTM_ICR0_IEMPTY ||
        (p->ISR & TX_ACTIVE)) {
        ++tx_late;
        return false;
    }
    p->A3 = wave->count - 1;
    p->B3 = epoch;
    p->OFIFO3 = wave->pairs[0];
    return transmit_words(wave);
}

/* Decode packets that do not need the fast turnaround, including control
 * tokens, ACKs and control writes of an unexpected size. */
static USB_FAST void finish_rx(uint32_t marker)
{
    unsigned count = word_count, remaining = (marker >> 16) & 0x7fff;
    word_count = 0;
    if (count > 6 || remaining > 15 || !count || (uint8_t)rx_words[0] != 0x80) {
        usb_device_drop_packet();
        return;
    }
    unsigned tail_bits = 15 - remaining;
    unsigned n = count * 2 + tail_bits / 8;
    uint16_t tail = (uint16_t)marker >> (16 - tail_bits);
    unsigned extra = tail_bits % 8;
    if (n < 2 || n > 12 || extra > 6 ||
        (tail >> (tail_bits - extra)) != ((1U << extra) - 1)) {
        usb_device_drop_packet();
        return;
    }
    rx_words[count] = tail;
    uint16_t crc = tail_bits >= 8 ? usb_crc_byte(rx_crc, tail) : rx_crc;
    usb_device_packet((const uint8_t *)rx_words + 1, n - 1, crc == 0xb001);
    ++packets;
}

/* Read the rest of an IN token or an addressed control data packet while it
 * arrives. Select and prepare the reply before EOP, then use one FIFO write
 * to start TX only after validating the CRC, length and trailing dribble. */
static USB_FAST void receive_response_packet(unsigned pid, unsigned words,
                                             const struct usb_wave *wave)
{
    PTM_TypeDef *p = hwp_ptm1;
    bool is_in = pid == PID_IN;
    /* At this point only SYNC+PID has been popped. An empty RX FIFO after
     * reading B2 proves that this packet has not posted its EOP yet. */
    unsigned epoch = (uint16_t)(p->B2 + 1U);
    bool early = (p->ICR0 & (PTM_ICR0_IEMPTY | PTM_ICR0_IOF)) == PTM_ICR0_IEMPTY &&
                 !(p->ISR & TX_ACTIVE);
    struct usb_in_choice choices[2];
    unsigned ack_type = 0;
    if (early) p->B3 = epoch;
    if (is_in) usb_device_in_choices(choices);
    else if (early) p->A3 = wave->count - 1;
    uint16_t crc = 0xffff;
    for (unsigned i = 1; i < words; ++i) {
        uint32_t word;
        if (!read_rx_word(&word)) { word_count = 8; usb_device_drop_packet(); return; }
        if (word & (1UL << 31)) {
            word_count = 0;
            usb_device_drop_packet();
            return;
        }
        rx_words[i] = word;
        if (!is_in && i + 1 < words)
            crc = usb_crc_byte(usb_crc_byte(crc, word), word >> 8);
    }
    bool crc_ok = is_in || rx_words[words - 1] == (uint16_t)~crc;
    if (is_in) {
        unsigned field = rx_words[1];
        if (field == choices[0].token || field == choices[1].token) {
            const struct usb_in_choice *choice = &choices[field == choices[1].token];
            wave = choice->wave;
            ack_type = choice->ack;
        } else wave = usb_device_other_in(field);
        if (early && wave) p->A3 = wave->count - 1;
    }
    uint32_t last;
    if (!read_rx_word(&last)) { word_count = 8; usb_device_drop_packet(); return; }
    if (!(last & (1UL << 31)) || !whole_word_tail(last)) {
        /* Preserve the actual payload for a protocol STALL on excess OUT data.
         * A malformed IN token will be ignored by the normal token decoder. */
        word_count = words;
        data_packet = !is_in;
        rx_crc = usb_crc_byte(usb_crc_byte(crc, rx_words[words - 1]), rx_words[words - 1] >> 8);
        if (last & (1UL << 31)) finish_rx(last);
        else {
            rx_words[word_count++] = last;
            rx_crc = usb_crc_byte(usb_crc_byte(rx_crc, last), last >> 8);
        }
        return;
    }
    word_count = 0;
    bool sent = false;
    if (wave && crc_ok) {
        if (early) {
            p->OFIFO3 = wave->pairs[0];
            sent = transmit_words(wave);
        } else ++tx_late;
    }
    ++packets;
    if (is_in) {
        if (wave) usb_device_in_sent(ack_type, sent);
        else usb_device_drop_packet();
    } else usb_device_out_sent(pid, (const uint8_t *)rx_words + 2, crc_ok, sent);
}

USB_FAST void PTM1_CORE0_IRQHandler(void)
{
    PTM_TypeDef *p = hwp_ptm1;
    p->ISR = PTM_ISR_EVT0;
    for (;;) {
        unsigned status = p->ICR0;
        if (status & PTM_ICR0_IOF) {
            /* Input never stalls the independent EOP clock. After lost words,
             * flush RX, discard through the next delimiter and retain the USB
             * address, endpoint toggles and any in-progress control transfer. */
            ++rx_overflows;
            p->CER = PTM_CER_RST0 | PTM_CER_EN2 | PTM_CER_EN3;
            p->CCR0 = REPEAT_AT(RX_NOTIFY, RX_MUTE);
            p->ICR0 = PTM_ICR0_IFIFO;
            word_count = 8;
            data_packet = false;
            usb_device_drop_packet();
            p->CER = RUN_RX | PTM_CER_EN3;
            continue;
        }
        if (status & PTM_ICR0_IEMPTY) break;
        uint32_t word = p->IFIFO0;
        if (word & (1UL << 31)) { finish_rx(word); continue; }
        if (!word_count) {
            unsigned pid = (uint16_t)word >> 8;
            const struct usb_wave *reply = usb_device_out_response(pid);
            if ((uint8_t)word == 0x80 && (pid == PID_IN || reply)) {
                rx_words[0] = word;
                receive_response_packet(pid, pid == PID_DATA0 ? 6 : 2, reply);
                continue;
            }
            data_packet = pid == PID_DATA0 || pid == PID_DATA1;
            rx_crc = 0xffff;
        } else if (data_packet) {
            rx_crc = usb_crc_byte(usb_crc_byte(rx_crc, word), word >> 8);
        }
        if (word_count < 7) rx_words[word_count] = word;
        ++word_count;
    }
}

static void start_cores(void)
{
    PTM_TypeDef *p = hwp_ptm1;
    p->CCR0 = REPEAT_AT(RX_NOTIFY, RX_MUTE);
    p->ICR0 = PTM_ICR0_IFIFO;
    p->CCR2 = REPEAT_AT(15, 0);
    p->Y2 = USB_J;
    reset_tx();
}

void PTM1_CORE3_IRQHandler(void)
{
    hwp_ptm1->ISR = RESET_IRQ;
    ++resets;
    reset_tx();
    while (!(hwp_ptm1->ICR0 & PTM_ICR0_IEMPTY)) (void)hwp_ptm1->IFIFO0;
    word_count = 0;
    usb_device_reset();
}

static void reset_link(bool enable)
{
    rt_base_t level = rt_hw_interrupt_disable();
    PTM_TypeDef *p = hwp_ptm1;
    p->IER = 0;
    p->CER = RESET_CORES;
    p->DOECR = 3;
    p->ISR = 0xffff;
    NVIC_ClearPendingIRQ(PTM1_CORE0_IRQn);
    NVIC_ClearPendingIRQ(PTM1_CORE3_IRQn);
    word_count = 0;
    usb_device_reset();
    if (enable) {
        p->IER = PTM_IER_EVTIE0 | PTM_IER_EVTIE3;
        start_cores();
    }
    rt_hw_interrupt_enable(level);
}

static void detach(void)
{
    CLEAR_BIT(hwp_hpsys_cfg->USBCR, HPSYS_CFG_USBCR_DP_EN | HPSYS_CFG_USBCR_USB_EN |
                                     HPSYS_CFG_USBCR_DM_PD);
    reset_link(false);
}

static bool attach(void)
{
    /* SOFTCONN and SESSION latch the pad's D+ pull-up. All native endpoint
     * IRQs stay masked. Gate the controller as soon as the pull-up is live,
     * during host attach debounce. PTM owns both data pins and all packets. */
    hwp_hpsys_cfg->ANAU_CR |= HPSYS_CFG_ANAU_CR_EN_BG;
    HAL_RCC_EnableModule(RCC_MOD_USBC);
    HAL_RCC_ResetModule(RCC_MOD_USBC);
    HAL_Delay_us(10);
    hwp_usbc->mode_48m = 3;
    hwp_usbc->power = 0;
    hwp_usbc->usbcfg |= USB_USBCFG_AVALID | USB_USBCFG_AVALID_DR;
    hwp_hpsys_cfg->USBCR |= HPSYS_CFG_USBCR_USB_EN | HPSYS_CFG_USBCR_DP_EN | HPSYS_CFG_USBCR_DM_PD;
    ++attach_attempts;
    rt_thread_mdelay(20);
    hwp_usbc->usbcfg |= USB_USBCFG_AVALID | USB_USBCFG_AVALID_DR;
    hwp_usbc->intrtxe = 0;
    hwp_usbc->intrrxe = 0;
    hwp_usbc->intrusbe = 0;
    NVIC_DisableIRQ(USBC_IRQn);
    reset_link(true);
    hwp_usbc->devctl |= USB_DEVCTL_SESSION;
    hwp_usbc->power = USB_POWER_SOFTCONN;
    rt_tick_t start = rt_tick_get();
    rt_tick_t timeout = rt_tick_from_millisecond(100);
    bool pulled_up = HAL_GPIO_ReadPin(hwp_gpio1, 35);
    while (!pulled_up && rt_tick_get() - start < timeout) {
        rt_thread_delay(1);
        pulled_up = HAL_GPIO_ReadPin(hwp_gpio1, 35);
    }
    hwp_usbc->mode_48m = 2;
    clock_mode = hwp_usbc->mode_48m;
    __DSB();
    HAL_RCC_DisableModule(RCC_MOD_USBC);
    if (!pulled_up) detach();
    return pulled_up;
}

bool usb_phy_init(void)
{
    if (HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) != 240000000 || aw9523_init() != 0) return false;
    HAL_RCC_EnableModule(RCC_MOD_PTM1);
    HAL_RCC_ResetModule(RCC_MOD_PTM1);
    detach();
    if (HAL_PIN_Set(PAD_PA36, PTM1_CH0, PIN_NOPULL, 1) ||
        HAL_PIN_Set(PAD_PA35, PTM1_CH1, PIN_NOPULL, 1)) return false;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    program_rx();
    program_turnaround();
    program_tx();
    /* The BSP gives SysTick priority zero. A 1 ms host poll can coincide
     * with that tick for many frames. Service the USB turnaround first. */
    NVIC_SetPriority(SysTick_IRQn, 2);
    NVIC_SetPriority(PTM1_CORE0_IRQn, 0);
    NVIC_SetPriority(PTM1_CORE3_IRQn, 0);
    NVIC_EnableIRQ(PTM1_CORE0_IRQn);
    NVIC_EnableIRQ(PTM1_CORE3_IRQn);
    return true;
}

void usb_phy_reconnect(void)
{
    reconnect_requested = true;
}

void usb_phy_run(void)
{
    bool connected = false;
    uint32_t previous_rx = 0;
    rt_thread_mdelay(250);
    for (;;) {
        uint32_t rx = packets;
        bool present = (connected && rx != previous_rx) || aw9523_get_pin(AW9523_PIN_USB_DET);
        previous_rx = rx;
        if (connected && (!present || reconnect_requested)) {
            detach();
            connected = false;
            reconnect_requested = false;
            rt_thread_mdelay(350);
        } else if (present && !connected) {
            reconnect_requested = false;
            connected = attach();
        }
        rt_thread_mdelay(20);
    }
}

void usb_status_line(const char *format, ...)
{
    char line[RT_CONSOLEBUF_SIZE];
    va_list args;
    va_start(args, format);
    rt_vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    /* The BSP's polling UART masks IRQs for each character. At 1 Mbaud
     * 24 characters take 240 us. Leave a full USB poll between chunks. */
    rt_size_t len = rt_strlen(line);
    for (rt_size_t pos = 0; pos < len; pos += 24) {
        rt_kprintf("%.24s", line + pos);
        rt_thread_mdelay(2);
    }
}

void usb_phy_status(void)
{
    usb_status_line("PTM PA35=D+ PA36=D- HCLK=%u USBCclk=%u mode48=%u resets=%u RX=%u TX=%u TX_abort=%u\n",
        HAL_RCC_GetHCLKFreq(CORE_ID_HCPU), !!(hwp_hpsys_rcc->ENR2 & HPSYS_RCC_ENR2_USBC),
        clock_mode, resets, packets, tx_count, tx_aborts);
    usb_status_line("TX_late=%u RX_overflow=%u\n", tx_late, rx_overflows);
    usb_status_line("VBUS=%u attach=%u USBCR=%x CER=%x PC=%u/%u pins=%u%u\n",
        aw9523_get_pin(AW9523_PIN_USB_DET), attach_attempts, hwp_hpsys_cfg->USBCR,
        hwp_ptm1->CER, hwp_ptm1->PC0, hwp_ptm1->PC3, HAL_GPIO_ReadPin(hwp_gpio1,35),
        HAL_GPIO_ReadPin(hwp_gpio1,36));
}
