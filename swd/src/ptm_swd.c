#include "DAP_config.h"
#include "DAP.h"
#include "ptm_ins.h"
#include <string.h>

/* Descriptor bits 7:0 are the bit count minus one. TX also consumes a data
 * word. A header releases SWDIO and chains straight into the queued RX. */
enum { SHIFT_TX = 1U << 8, SHIFT_HEADER = 2U << 8 };
enum { TX_BIT = 5, TX_REPORT = 10, RX_BIT = 13 };
/* A PTM IO delay is six bits. One TX low instruction can span 64 ticks. */
enum { MIN_BIT_TICKS = 3, MAX_BIT_TICKS = 128, SLOW_BIT_TICKS = 20 };
enum { FAST_SAMPLE_TICK = 7, MAX_PENDING = (FAST_SAMPLE_TICK + 1) / MIN_BIT_TICKS };
/* Two setup instructions, three per priming pulse, three for the bit, its
 * loop branch, the falling edge, the pending samples and the FIFO report. */
enum { SHIFTER_WORDS = RX_BIT + 2 + 3 * MAX_PENDING + 3 + 1 + 1 + MAX_PENDING + 1 };
static uint32_t bit_ticks;
static uint32_t divider;
static uint32_t host_clock_hz = DAP_DEFAULT_SWJ_CLOCK;
static bool sequence_ok = true;

/* Measured at 240 MHz from the low-going PTM instruction. The loop branch
 * occupies the last high tick, so move a sample there to the following tick. */
static unsigned rx_sample_tick(void)
{
    if (divider != 1 || bit_ticks >= 12) return bit_ticks / 4;
    unsigned sample = FAST_SAMPLE_TICK;
    if (sample % bit_ticks == bit_ticks - 1) ++sample;
    return sample;
}

/* Emit exactly n clocks. At high rates, clock the first pending bits without
 * shifting stale input into the 32-bit Y register. Sample the last bits with
 * SWCLK low. For short runs (n <= pending) the extra shifts fit in Y and
 * the caller takes only its most recent n bits. */
static unsigned build_receiver(uint32_t *code, unsigned low, unsigned high)
{
    unsigned sample = rx_sample_tick();
    unsigned phase = sample % bit_ticks;
    unsigned pending = sample / bit_ticks;
    unsigned pc = RX_BIT;
    if (pending) {
        unsigned first_sample = pc + 2 + 3 * pending;
        code[pc++] = PTM_SET(PTM_B, PTM_ZERO, OP_OR, pending);
        code[pc++] = PTM_JMP(JMP_TCM0 + first_sample, PTM_A, JMP_LT, PTM_B, 0);
        for (unsigned i = 0; i < pending; ++i) {
            code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_L, IO_NOP, low - 1);
            code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_H, IO_NOP, high - 2);
            /* n > pending, so each branch consumes one bit from A. */
            code[pc] = PTM_JMP(JMP_TCM0 + pc + 1, PTM_A, JMP_NEQDEC, PTM_ZERO, 0);
            ++pc;
        }
    }
    unsigned loop = pc;
    if (phase == 0 || phase == low) {
        code[pc++] = PTM_IO(phase == 0 ? IO_PULL1 : IO_PUSH0, IO_OUT1_L, IO_NOP, low - 1);
        code[pc++] = PTM_IO(phase == low ? IO_PULL1 : IO_PUSH0, IO_OUT1_H, IO_NOP, high - 2);
    } else if (phase < low) {
        code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_L, IO_NOP, phase - 1);
        code[pc++] = PTM_IO(IO_PULL1, IO_NOP, IO_NOP, low - phase - 1);
        code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_H, IO_NOP, high - 2);
    } else {
        code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_L, IO_NOP, low - 1);
        code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_H, IO_NOP, phase - low - 1);
        code[pc++] = PTM_IO(IO_PULL1, IO_NOP, IO_NOP, bit_ticks - phase - 2);
    }
    code[pc++] = PTM_JMP(JMP_TCM0 + loop, PTM_A, JMP_NEQDEC, PTM_ZERO, 0);
    if (!pending || phase) {
        code[pc++] = PTM_IO(IO_PUSH0, IO_OUT1_L, IO_NOP, pending ? phase - 1 : 0);
    }
    while (pending) {
        --pending;
        code[pc++] = PTM_IO(IO_PULL1, IO_OUT1_L, IO_NOP, pending ? bit_ticks - 1 : 0);
    }
    code[pc] = PTM_SET(PTM_FIFO, PTM_Y, OP_OR, 0);
    return pc;
}

static void start_shifter(void)
{
    unsigned low = bit_ticks / 2;
    unsigned high = bit_ticks - low;
    uint32_t shifter[SHIFTER_WORDS] = {
        PTM_SET(PTM_B, PTM_FIFO, OP_OR, 0),
        PTM_SET(PTM_A, PTM_B, OP_AND, 255),
        PTM_SET(PTM_B, PTM_B, OP_LSR, 8),
        PTM_JMP(JMP_TCM0 + RX_BIT, PTM_B, JMP_EQ, PTM_ZERO, 0),
        PTM_SET(PTM_X, PTM_FIFO, OP_OR, 0),
        [TX_BIT] = PTM_IO(IO_PUSH1, IO_OUT1_L, IO_NOP, low - 1),
        /* The loop branch consumes the last tick of each high phase. */
        PTM_IO(IO_PUSH0, IO_OUT1_H, IO_NOP, high - 2),
        PTM_JMP(JMP_TCM0 + TX_BIT, PTM_A, JMP_NEQDEC, PTM_ZERO, 0),
        PTM_IO(IO_PUSH0, IO_OUT1_L, IO_NOP, 0),
        PTM_SET(PTM_B, PTM_B, OP_LSR, 1),
        [TX_REPORT] = 0,  /* Patched to the report instruction below. */
        /* IO_PUSH1 drove the park bit. Toggle just SWDIO's OE to release it. */
        PTM_SET(PTM_OEREV, PTM_ZERO, OP_OR, SWDIO_MASK),
        PTM_JMP(JMP_TCM0, PTM_ZERO, JMP_EQ, PTM_ZERO, 0)
    };
    _Static_assert(SHIFTER_WORDS <= 32, "core 0 uses the first two PTM TCM windows");
    unsigned last = build_receiver(shifter, low, high);
    shifter[TX_REPORT] = PTM_JMP(JMP_TCM0 + last, PTM_B, JMP_EQ, PTM_ZERO, 0);

    PTM_TypeDef *p = hwp_ptm1;
    p->CER = PTM_CER_RST0;
    for (unsigned i = 0; i <= last; ++i)
        ((volatile uint32_t *)PTM1_CORE0_TCM)[i] = shifter[i];
    p->ICR0 = PTM_ICR0_IRSH | PTM_ICR0_IFIFO | PTM_ICR0_IBLOCK;
    p->OCR0 = PTM_OCR0_ORSH | PTM_OCR0_OFIFO | PTM_OCR0_OBLOCK;
    /* After posting the sample, hardware repeats from the command FIFO read. */
    p->CCR0 = (last << PTM_CCR0_END0_Pos) | (255U << PTM_CCR0_REP_Pos) | (divider - 1);
    __DSB();
    p->CER = PTM_CER_EN0;
}

static bool apply_clock(uint32_t hz, bool report)
{
    uint32_t hclk = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU);
    if (!hz || !hclk) return false;

    uint32_t ticks = 1U + (hclk - 1U) / hz;
    uint32_t prescaler = 1;
    if (ticks > MAX_BIT_TICKS) {
        /* Keep the original waveform and prescaler at low speeds. */
        prescaler = 1U + (ticks - 1U) / SLOW_BIT_TICKS;
        if (prescaler > 256) return false;
        ticks = SLOW_BIT_TICKS;
    } else if (ticks < MIN_BIT_TICKS) {
        ticks = MIN_BIT_TICKS;
    }
    if (divider != prescaler || bit_ticks != ticks) {
        divider = prescaler;
        bit_ticks = ticks;
        start_shifter();
    }
    if (report) {
        uint32_t applied_div = 1U + (hwp_ptm1->CCR0 & PTM_CCR0_PSC_Msk);
        rt_kprintf("SWCLK request=%u Hz hclk=%u div=%u ticks=%u rate=%u Hz rx_sample=%u\n",
                   hz, hclk, applied_div, bit_ticks, hclk / (applied_div * bit_ticks), rx_sample_tick());
    }
    return true;
}

bool ptm_swd_clock(uint32_t hz)
{
    if (!apply_clock(hz, true)) return false;
    host_clock_hz = hz;
    return true;
}

void ptm_swd_selftest_clock(bool active)
{
    apply_clock(active ? DAP_DEFAULT_SWJ_CLOCK : host_clock_hz, false);
}

bool ptm_swd_local_clock(uint32_t hz)
{
    return apply_clock(hz, true); /* Preserve the USB host's selected clock. */
}

bool ptm_swd_init(void)
{
    HAL_RCC_EnableModule(RCC_MOD_PTM1);
    HAL_RCC_ResetModule(RCC_MOD_PTM1);
    divider = 0;
    return HAL_PIN_Set(PAD_PA52, PTM1_CH0, PIN_PULLUP, 1) == 0 &&
           HAL_PIN_Set(PAD_PA53, PTM1_CH1, PIN_NOPULL, 1) == 0 &&
           ptm_swd_clock(DAP_DEFAULT_SWJ_CLOCK);
}

/* Each batch below fits in the four-word OFIFO even before PTM consumes it.
 * RX needs only its descriptor. Each ordinary phase posts one IFIFO word. */
static void queue_rx(unsigned n)
{
    hwp_ptm1->OFIFO0 = n - 1;
}

static void queue_tx(unsigned mode, unsigned n, uint32_t data)
{
    hwp_ptm1->OFIFO0 = mode | (n - 1);
    hwp_ptm1->OFIFO0 = data;
}

static bool finish_batch(uint32_t *results, unsigned count)
{
    PTM_TypeDef *p = hwp_ptm1;
    rt_tick_t started = rt_tick_get();
    for (unsigned i = 0; i < count; ++i) {
        while (p->ICR0 & PTM_ICR0_IEMPTY) {
            if ((p->ISR & (PTM_ISR_ERR0 | PTM_ISR_TCM0)) ||
                rt_tick_get() - started >= rt_tick_from_millisecond(50)) {
                rt_kprintf("PTM stopped at PC=%u ISR=%08x\n", p->PC0, p->ISR);
                start_shifter();
                p->DOECR = SWDIO_MASK;
                p->DOCR = SWCLK_MASK;
                return false;
            }
        }
        results[i] = p->IFIFO0;
    }
    return true;
}

static bool shift(bool output, unsigned n, uint32_t data, uint32_t *sample)
{
    if (output) {
        queue_tx(SHIFT_TX, n, data);
    } else {
        hwp_ptm1->DOECR = SWDIO_MASK;
        queue_rx(n);
    }
    uint32_t raw;
    if (!finish_batch(&raw, 1)) return false;
    if (sample) *sample = raw >> (32U - n);
    return true;
}

static bool clock_padding(bool output, unsigned clocks)
{
    while (clocks) {
        unsigned n = clocks > 32 ? 32 : clocks;
        if (!shift(output, n, 0, NULL)) return false;
        clocks -= n;
    }
    return true;
}

static bool sequence(unsigned bits, const uint8_t *out, uint8_t *in)
{
    while (bits) {
        unsigned n = bits > 32 ? 32 : bits;
        unsigned bytes = (n + 7) / 8;
        uint32_t word = 0;
        if (out) memcpy(&word, out, bytes);
        if (!shift(out != NULL, n, word, in ? &word : NULL)) return false;
        if (out) out += bytes;
        if (in) {
            memcpy(in, &word, bytes);
            in += bytes;
        }
        bits -= n;
    }
    return true;
}

void SWJ_Sequence(uint32_t bits, const uint8_t *out)
{
    sequence_ok = sequence(bits, out, NULL);
}

void SWD_Sequence(uint32_t info, const uint8_t *out, uint8_t *in)
{
    unsigned bits = info & SWD_SEQUENCE_CLK;
    bool read = (info & SWD_SEQUENCE_DIN) != 0;
    sequence_ok &= sequence(bits ? bits : 64, read ? NULL : out, read ? in : NULL);
}

bool ptm_swd_sequence_ok(void)
{
    bool ok = sequence_ok;
    sequence_ok = true;
    return ok;
}

void ptm_swd_line_reset(void)
{
    static const uint8_t activate[] = {
        0xff,0xff,0xff,0xff,0xff,0xff,0xff, 0x9e,0xe7,
        0xff,0xff,0xff,0xff,0xff,0xff,0xff, 0x00
    };
    SWJ_Sequence(sizeof(activate) * 8, activate);
}

uint8_t SWD_Transfer(uint32_t request, uint32_t *data)
{
    uint32_t req = request & 15;
    uint32_t header = 0x81U | (req << 1) | ((uint32_t)__builtin_parity(req) << 5);
    bool read = (req & DAP_TRANSFER_RnW) != 0;
    unsigned trn = DAP_Data.swd_conf.turnaround;
    bool always = DAP_Data.swd_conf.data_phase != 0;
    /* A write always hands the bus back after ACK, including WAIT/FAULT. */
    unsigned ack_clocks = trn + 3 + (read ? 0 : trn);
    uint32_t results[3];
    queue_tx(SHIFT_HEADER, 8, header);
    queue_rx(ack_clocks);
    if (!finish_batch(results, 1)) return DAP_TRANSFER_ERROR;
    uint32_t ack = ((results[0] >> (32 - ack_clocks)) >> trn) & 7U;

    if (ack == DAP_TRANSFER_OK) {
        unsigned idle = DAP_Data.transfer.idle_cycles;
        if (idle < 8) idle = 8; /* The host can stop the clock after this packet. */
        unsigned first_idle;
        if (read) {
            first_idle = idle > 32 ? 32 : idle;
            queue_rx(32);
            queue_rx(1 + trn);
            queue_tx(SHIFT_TX, first_idle, 0);
            if (!finish_batch(results, 3)) return DAP_TRANSFER_ERROR;
            unsigned parity = (results[1] >> (31 - trn)) & 1U;
            if ((unsigned)__builtin_parity(results[0]) != parity) ack = DAP_TRANSFER_ERROR;
            else if (data) *data = results[0];
        } else {
            uint32_t word = data ? *data : 0;
            first_idle = idle > 31 ? 31 : idle;
            queue_tx(SHIFT_TX, 32, word);
            queue_tx(SHIFT_TX, 1 + first_idle, __builtin_parity(word));
            if (!finish_batch(results, 2)) return DAP_TRANSFER_ERROR;
        }
        if (!clock_padding(true, idle - first_idle)) return DAP_TRANSFER_ERROR;
    } else if (ack == DAP_TRANSFER_WAIT || ack == DAP_TRANSFER_FAULT) {
        if (read && !clock_padding(false, trn + (always ? 33 : 0))) return DAP_TRANSFER_ERROR;
        if (!read && always && !clock_padding(true, 33)) return DAP_TRANSFER_ERROR;
    } else {
        if (!clock_padding(false, 33 + (read ? trn : 0))) return DAP_TRANSFER_ERROR;
        ack = DAP_TRANSFER_ERROR;
    }
    hwp_ptm1->DOCR = SWDIO_MASK;
    hwp_ptm1->DOESR = SWDIO_MASK;
    return (uint8_t)ack;
}
