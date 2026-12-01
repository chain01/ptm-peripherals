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
enum { RX_SAMPLE = 10, RX_ONE = 19, RX_STORE = 24, RX_STUFF = 29,
       RX_EOP = 31, RX_BAD = 44, RX_MUTE = 46, TX_ACTIVE = 1 << 4,
       TX_WINDOW = 1 << 6 };
#define GOTO(n,d) PTM_JMP(JMP_TCM0 + (n), PTM_ZERO, JMP_EQ, PTM_ZERO, (d))
#define DELAY(d) PTM_IO(IO_PUSH0, IO_NOP, IO_NOP, (d))
#define UNBOUNDED_PC (255U << PTM_CCR0_END0_Pos)

static volatile uint32_t packets, resets, tx_count, tx_aborts;
static volatile bool reconnect_requested;
static unsigned clock_mode, attach_attempts;

static void program_rx(void)
{
    /* XH holds the previous K-wire level, XL both live wires, YL the last
     * sixteen decoded bits, YH the forbidden SE1, A the remaining bits in a
     * FIFO word, and B the remaining ones before a stuffed transition. All three
     * paths return to RX_SAMPLE in precisely twenty ticks. */
    static const uint32_t first[] = {
        PTM_WAIT(WAIT_IN1, 1, 0), PTM_WAIT(WAIT_IN1, 0, 0),
        PTM_JMP(JMP_TCM0 + RX_MUTE, PTM_EVT4, JMP_EQEVT, PTM_ALL1, 0),
        PTM_SET(PTM_EVTC, PTM_ZERO, OP_OR, TX_WINDOW),
        DELAY(0),
        PTM_SET(PTM_XH, PTM_ZERO, OP_OR, 0),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 15),
        PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6),
        PTM_SET(PTM_YH, PTM_ZERO, OP_OR, 3), DELAY(1),
        [RX_SAMPLE] = PTM_SET(PTM_XL, PTM_IN, OP_AND, 3),
        PTM_JMP(JMP_TCM0 + RX_EOP, PTM_XL, JMP_EQ, PTM_ZERO, 0),
        PTM_JMP(JMP_TCM0 + RX_BAD, PTM_XL, JMP_EQ, PTM_YH, 0),
        PTM_JMP(JMP_TCM0 + RX_ONE, PTM_IN0, JMP_EQCH, PTM_XH, 0),
        PTM_SET(PTM_XH, PTM_XL, OP_AND, 1),
        PTM_JMP(JMP_TCM0 + RX_STUFF, PTM_B, JMP_EQ, PTM_ZERO, 0),
        PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6),
        PTM_SET(PTM_YL, PTM_YL, OP_LSR, 1), GOTO(RX_STORE, 0),
        [RX_ONE] = PTM_JMP(JMP_TCM0 + RX_BAD, PTM_B, JMP_EQ, PTM_ZERO, 0),
        PTM_SET(PTM_B, PTM_B, OP_ADD, -1),
        PTM_SET(PTM_YL, PTM_YL, OP_LSR, 1),
        PTM_SET(PTM_YL, PTM_YL, OP_OR, 0x8000), DELAY(0),
        [RX_STORE] = PTM_JMP(JMP_TCM0 + RX_SAMPLE, PTM_A, JMP_NEQDEC, PTM_ZERO, 10),
        PTM_SET(PTM_FIFO, PTM_YL, OP_OR, 0), PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, 1),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 15), GOTO(RX_SAMPLE, 6),
        [RX_STUFF] = PTM_SET(PTM_B, PTM_ZERO, OP_OR, 6), GOTO(RX_SAMPLE, 12)
    };
    /* Check SE0 duration in the same core. Even disjoint code in a TCM bank
     * cannot be fetched by two cores simultaneously. TX owns bank 3. */
    static const uint32_t tail[] = {
        PTM_SET(PTM_FIFO, PTM_YL, OP_OR, 0), PTM_SET(PTM_XH, PTM_ZERO, OP_OR, 1),
        PTM_SET(PTM_XL, PTM_A, OP_OR, 0), PTM_SET(PTM_FIFO, PTM_X, OP_OR, 0),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, 1),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 959),
        PTM_JMP(JMP_TCM41, PTM_IN1, JMP_EQCH, PTM_ALL1, 0),
        PTM_JMP(JMP_TCM37, PTM_A, JMP_NEQDEC, PTM_ZERO, 0),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, 8), PTM_WAIT(WAIT_IN1, 1, 0),
        DELAY(28), PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, TX_WINDOW), GOTO(0, 0),
        PTM_SET(PTM_A, PTM_ZERO, OP_OR, 255), GOTO(RX_EOP, 0),
        PTM_WAIT(WAIT_EVT4, 0, 0), GOTO(0, 0)
    };
    _Static_assert(sizeof(first) / sizeof(*first) == RX_EOP, "RX branch addresses");
    _Static_assert(RX_EOP + sizeof(tail) / sizeof(*tail) == 48, "RX owns three TCM banks");
    volatile uint32_t *tcm = PTM1_CORE0_TCM;
    for (unsigned i = 0; i < sizeof(first) / sizeof(*first); ++i) tcm[i] = first[i];
    for (unsigned i = 0; i < sizeof(tail) / sizeof(*tail); ++i) tcm[RX_EOP + i] = tail[i];
}

static void program_tx(void)
{
    /* Header gives the exact number of symbols, then each FIFO word contains
     * sixteen D-/D+ pairs. The reload and non-reload paths are both 20 ticks. */
    static const uint32_t code[] = {
        PTM_SET(PTM_A, PTM_FIFO, OP_OR, 0), PTM_WAIT(WAIT_EVT6, 1, 6),
        PTM_SET(PTM_EVTS, PTM_ZERO, OP_OR, TX_ACTIVE),
        PTM_SET(PTM_X, PTM_FIFO, OP_OR, 0), PTM_SET(PTM_B, PTM_ZERO, OP_OR, 15),
        PTM_IO(IO_PUSH2, IO_NOP, IO_NOP, 13),
        PTM_JMP(JMP_TCM10, PTM_A, JMP_EQ, PTM_ZERO, 5), PTM_SET(PTM_A, PTM_A, OP_ADD, -1),
        PTM_JMP(JMP_TCM5, PTM_B, JMP_NEQDEC, PTM_ZERO, 3), GOTO(3, 0),
        PTM_SET(PTM_OEREV, PTM_ZERO, OP_OR, 3),
        PTM_SET(PTM_EVTC, PTM_ZERO, OP_OR, TX_ACTIVE), GOTO(0, 0)
    };
    _Static_assert(sizeof(code) / sizeof(*code) <= 16, "TX fits bank 3");
    volatile uint32_t *tcm = PTM1_CORE3_TCM;
    for (unsigned i = 0; i < sizeof(code) / sizeof(*code); ++i) tcm[i] = code[i];
}

static void reset_tx(void)
{
    PTM_TypeDef *p = hwp_ptm1;
    p->CER = PTM_CER_EN0 | PTM_CER_RST3;
    p->DOECR = 3;
    p->ISR = TX_ACTIVE;
    p->CCR3 = UNBOUNDED_PC;
    p->ICR3 = 0;
    p->OCR3 = PTM_OCR0_OFIFO | PTM_OCR0_ORSH | PTM_OCR0_OBLOCK;
    p->CER = PTM_CER_EN0 | PTM_CER_EN3;
}

USB_FAST bool usb_phy_send(const struct usb_wave *wave)
{
    PTM_TypeDef *p = hwp_ptm1;
    if (!wave->count || wave->count > 116 || !(p->OCR3 & PTM_OCR0_OEMPTY)) return false;
    p->OFIFO3 = wave->count - 1;
    unsigned n = (wave->count + 15U) / 16U;
    /* The empty four-word FIFO can accept the header and up to three words
     * immediately. Give Core3 its first symbols before polling the bus. */
    unsigned i = 0;
    for (; i < n && i < 3; ++i) p->OFIFO3 = wave->pairs[i];
    uint32_t start = DWT->CYCCNT;
    for (; i < n; ++i) {
        while (p->OCR3 & PTM_OCR0_OFULL) {
            if (DWT->CYCCNT - start > 12000U) {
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

/* Every full sixteen-bit word and the EOP marker wake the CPU. Keeping
 * partial packets between interrupts lets the RTOS run between USB bytes,
 * including when another device on the same hub is being polled heavily. */
static uint16_t rx_words[7];
static unsigned word_count;
static bool data_packet;
static uint16_t rx_crc, crc_before_tail;

static USB_FAST void finish_rx(unsigned remaining)
{
    unsigned count = word_count;
    word_count = 0;
    /* An IN token is two whole 16-bit words, optionally followed by up to
     * six dribble ones. Its EOP-to-response deadline is only a few bit times. */
    if (count == 3 && rx_words[0] == (0x80 | (PID_IN << 8)) &&
        remaining <= 15 && remaining >= 9 &&
        ((uint16_t)~rx_words[2] >> (remaining + 1)) == 0) {
        usb_device_token(PID_IN, rx_words[1]);
        ++packets;
        return;
    }
    if (!count || count > 7 || remaining > 15) return;
    unsigned tail_bits = 15 - remaining;
    unsigned n = (count - 1) * 2 + tail_bits / 8;
    uint16_t tail = rx_words[count - 1] >> (16 - tail_bits);
    unsigned extra = tail_bits % 8;
    if (n < 2 || n > 12 || extra > 6) return;
    /* Accept hub dribble only when the trailing partial byte is all ones. */
    if ((tail >> (tail_bits - extra)) != ((1U << extra) - 1)) return;
    rx_words[count - 1] = tail;
    const uint8_t *bytes = (const uint8_t *)rx_words; /* Cortex-M is little endian. */
    if (bytes[0] != 0x80) return;
    uint16_t crc = crc_before_tail;
    if (data_packet && tail_bits >= 8) crc = usb_crc_byte(crc, tail);
    /* Including the on-wire CRC produces the USB CRC16 residue 0xb001. */
    usb_device_packet(bytes + 1, n - 1, crc == 0xb001);
    ++packets;
}

USB_FAST void PTM1_CORE0_IRQHandler(void)
{
    PTM_TypeDef *p = hwp_ptm1;
    p->ISR = PTM_ISR_EVT0;
    while (!(p->ICR0 & PTM_ICR0_IEMPTY)) {
        uint32_t word = p->IFIFO0;
        if (word & 0x10000) finish_rx(word & 0xffff);
        else {
            if (!word_count) {
                unsigned pid = word >> 8;
                data_packet = pid == PID_DATA0 || pid == PID_DATA1;
                rx_crc = 0xffff;
            } else if (data_packet) {
                crc_before_tail = rx_crc;
                rx_crc = usb_crc_byte(usb_crc_byte(rx_crc, word), word >> 8);
            }
            if (word_count < 7) rx_words[word_count] = word;
            ++word_count;
        }
    }
}

void PTM1_CORE3_IRQHandler(void)
{
    hwp_ptm1->ISR = PTM_ISR_EVT3;
    ++resets;
    reset_tx();
    word_count = 0;
    usb_device_reset();
}

static void reset_link(bool enable)
{
    rt_base_t level = rt_hw_interrupt_disable();
    PTM_TypeDef *p = hwp_ptm1;
    p->IER = 0;
    p->CER = PTM_CER_RST0 | PTM_CER_RST3;
    p->DOECR = 3;
    p->ISR = 0xffff;
    NVIC_ClearPendingIRQ(PTM1_CORE0_IRQn);
    NVIC_ClearPendingIRQ(PTM1_CORE3_IRQn);
    word_count = 0;
    usb_device_reset();
    if (enable) {
        p->CCR0 = UNBOUNDED_PC;
        p->ICR0 = PTM_ICR0_IFIFO | PTM_ICR0_IBLOCK;
        p->IER = PTM_IER_EVTIE0 | PTM_IER_EVTIE3;
        reset_tx();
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
    program_tx();
    /* The BSP gives SysTick priority zero. A 1 ms host poll can coincide
     * with that tick for many frames. Service the USB turnaround first. */
    NVIC_SetPriority(SysTick_IRQn, 2);
    NVIC_SetPriority(PTM1_CORE0_IRQn, 0);
    NVIC_SetPriority(PTM1_CORE3_IRQn, 1);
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
    usb_status_line("VBUS=%u attach=%u USBCR=%x CER=%x PC=%u/%u pins=%u%u\n",
        aw9523_get_pin(AW9523_PIN_USB_DET), attach_attempts, hwp_hpsys_cfg->USBCR,
        hwp_ptm1->CER, hwp_ptm1->PC0, hwp_ptm1->PC3, HAL_GPIO_ReadPin(hwp_gpio1,35),
        HAL_GPIO_ReadPin(hwp_gpio1,36));
}
