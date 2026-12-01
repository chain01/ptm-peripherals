#include <rtconfig.h>  /* The SDK memory map derives PSRAM_SIZE from the board configuration. */
#include "DAP_config.h"
#include "DAP.h"
#include "swd_bench.h"
#include "swd_regs.h"
#include "mem_section.h"
#include <finsh.h>
#include <stdlib.h>
#include <string.h>

enum { WORDS = 1024, BLOCK_BYTES = WORDS * 4, SAFE_HZ = 1000000 };
_Static_assert(PSRAM_SIZE >= BLOCK_BYTES, "this benchmark requires board PSRAM");
enum { AP_CSW = 0, AP_TAR = 4, AP_IDR = 0xfc };
enum { C_DEBUGEN = 1, C_HALT = 2, C_STEP = 4, C_MASKINTS = 8, S_HALT = 1U << 17 };
#define DHCSR_ADDR 0xe000edf0U
#define DBGKEY     0xa05f0000U
#define RAM_ADDR   0x20002000U
#define FLASH_ADDR 0x08000000U

/* Keep the backup out of both measured buffers until restoration succeeds. */
static uint32_t original[WORDS], flash_ref[WORDS], verify[WORDS];
ALIGN(32) static uint32_t internal_buf[WORDS];
L2_RET_BSS_SECT_BEGIN(swd_bench)
ALIGN(32) static uint32_t psram_buf[WORDS] L2_RET_BSS_SECT(swd_bench);
L2_RET_BSS_SECT_END

static struct {
    uint32_t csw, tar, dhcsr;
    bool ap_saved, resume, dirty;
} target;

static bool ok(uint8_t status, const char *operation)
{
    if (status == DAP_TRANSFER_OK) return true;
    rt_kprintf("LOCAL error=%s SWD_status=%u\n", operation, status);
    return false;
}

static bool same(const uint32_t *actual, const uint32_t *expected, const char *operation)
{
    if (memcmp(actual, expected, BLOCK_BYTES) == 0) return true;
    for (unsigned i = 0; i < WORDS; ++i) {
        if (actual[i] != expected[i]) {
            rt_kprintf("LOCAL error=%s word=%u actual=%08x expected=%08x\n",
                       operation, i, actual[i], expected[i]);
            break;
        }
    }
    return false;
}

static uint32_t crc32_block(const uint32_t *words)
{
    const uint8_t *bytes = (const uint8_t *)words;
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < BLOCK_BYTES; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((0U - (crc & 1U)) & 0xedb88320U);
    }
    return ~crc;
}

static bool connect_target(void)
{
    uint32_t dp, ctrl, ap;
    if (!ptm_swd_local_clock(SAFE_HZ) || !swd_link_power_up(&dp, &ctrl) ||
        !ok(swd_ap_read(0, AP_IDR, &ap), "AP IDR")) return false;
    if (dp == 0x2ba01477U && ap == 0x24770011U) return true;
    rt_kprintf("LOCAL unexpected target DPIDR=%08x APIDR=%08x\n", dp, ap);
    return false;
}

static bool select_word_access(void)
{
    uint32_t csw = (target.csw & ~0x37U) | (1U << 25) | 0x12U;
    uint32_t reported, cpuid;
    return ok(swd_ap_write(0, AP_CSW, csw), "set CSW") &&
           ok(swd_ap_read(0, AP_CSW, &reported), "check CSW") && (reported & 0x37U) == 0x12U &&
           ok(swd_mem_read_words(0xe000ed00, &cpuid, 1), "CPUID") && cpuid == 0x412fc230U;
}

static bool wait_core(bool halted)
{
    for (unsigned i = 0; i < 50; ++i) {
        uint32_t dhcsr;
        if (!ok(swd_mem_read_words(DHCSR_ADDR, &dhcsr, 1), "DHCSR poll")) return false;
        if (((dhcsr & S_HALT) != 0) == halted) return true;
        rt_thread_mdelay(1);
    }
    rt_kprintf("LOCAL core transition timed out halted=%u\n", halted);
    return false;
}

static bool prepare_target(void)
{
    if (!connect_target() || !ok(swd_ap_read(0, AP_CSW, &target.csw), "save CSW") ||
        !ok(swd_ap_read(0, AP_TAR, &target.tar), "save TAR")) return false;
    target.ap_saved = true;
    if (!select_word_access() ||
        !ok(swd_mem_read_words(DHCSR_ADDR, &target.dhcsr, 1), "save DHCSR")) return false;
    rt_kprintf("LOCAL target CPUID=412fc230 initially_%s DHCSR=%08x\n",
               target.dhcsr & S_HALT ? "halted" : "running", target.dhcsr);
    if (!(target.dhcsr & S_HALT)) {
        if ((target.dhcsr & C_DEBUGEN) && (target.dhcsr & C_STEP)) return false;
        uint32_t halt = DBGKEY | C_DEBUGEN | C_HALT;
        if (target.dhcsr & C_DEBUGEN) halt |= target.dhcsr & C_MASKINTS;
        target.resume = true; /* Even a failed ACK can follow an effective write. */
        if (!ok(swd_mem_write_words(DHCSR_ADDR, &halt, 1), "halt") || !wait_core(true)) return false;
    }
    if (!ok(swd_mem_read_words(RAM_ADDR, original, WORDS), "backup SRAM") ||
        !ok(swd_mem_read_words(RAM_ADDR, verify, WORDS), "verify backup") ||
        !same(verify, original, "unstable SRAM") ||
        !ok(swd_mem_read_words(FLASH_ADDR, flash_ref, WORDS), "Flash reference") ||
        !ok(swd_mem_read_words(FLASH_ADDR, verify, WORDS), "verify Flash") ||
        !same(verify, flash_ref, "unstable Flash")) return false;
    rt_kprintf("LOCAL reference SRAM=%08x Flash=%08x (CRC32, 4096 bytes at 1 MHz)\n",
               crc32_block(original), crc32_block(flash_ref));
    return true;
}

static bool restore_once(void)
{
    if (!connect_target() || !select_word_access()) return false;
    if (target.dirty) {
        if (!wait_core(true) ||
            !ok(swd_mem_write_words(RAM_ADDR, original, WORDS), "restore SRAM") ||
            !ok(swd_mem_read_words(RAM_ADDR, verify, WORDS), "read restored SRAM") ||
            !same(verify, original, "restored SRAM")) return false;
        target.dirty = false;
        rt_kprintf("LOCAL restored SRAM=%08x bytes=%u verified\n", crc32_block(verify), BLOCK_BYTES);
    }
    if (target.resume) {
        uint32_t enable = DBGKEY | C_DEBUGEN | (target.dhcsr & C_MASKINTS);
        if (!(target.dhcsr & C_DEBUGEN)) enable = DBGKEY | C_DEBUGEN;
        if (!ok(swd_mem_write_words(DHCSR_ADDR, &enable, 1), "resume") || !wait_core(false)) return false;
        if (!(target.dhcsr & C_DEBUGEN)) {
            uint32_t disable = DBGKEY;
            if (!ok(swd_mem_write_words(DHCSR_ADDR, &disable, 1), "restore debug enable")) return false;
        }
        uint32_t state;
        if (!ok(swd_mem_read_words(DHCSR_ADDR, &state, 1), "check resume") ||
            ((state ^ target.dhcsr) & (S_HALT | C_DEBUGEN))) return false;
        target.resume = false;
        rt_kprintf("LOCAL core restored running DHCSR=%08x\n", state);
    }
    if (!ok(swd_ap_write(0, AP_TAR, target.tar), "restore TAR") ||
        !ok(swd_ap_write(0, AP_CSW, target.csw), "restore CSW")) return false;
    target.ap_saved = false;
    return true;
}

static bool restore_target(void)
{
    if (!target.ap_saved) return true;
    for (unsigned attempt = 0; attempt < 3; ++attempt)
        if (restore_once()) return true;
    rt_kprintf("LOCAL recovery pending; preserve probe power and use swd_bench restore\n");
    return false;
}

static void fill_pattern(uint32_t *dst, uint32_t seed)
{
    for (unsigned i = 0; i < WORDS; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        dst[i] = seed;
    }
}

static bool run_case(uint32_t *buf, uint32_t address, bool write, unsigned passes, uint32_t hclk)
{
    bool psram = buf == psram_buf;
    const uint32_t *ref = address == FLASH_ADDR ? flash_ref : original;
    uint64_t cycles = 0;
    for (unsigned pass = 0; pass < passes; ++pass) {
        if (write) {
            fill_pattern(buf, 0x85ebca6bU ^ (psram ? 0x80000000U : 0) ^ pass);
            target.dirty = true;
        } else {
            for (unsigned i = 0; i < WORDS; ++i) buf[i] = ~ref[i];
        }
        if (psram) SCB_CleanInvalidateDCache_by_Addr(buf, BLOCK_BYTES);
        __DSB();
        uint32_t start = DWT->CYCCNT;
        uint8_t status = write ? swd_mem_write_words(address, buf, WORDS)
                               : swd_mem_read_words(address, buf, WORDS);
        if (psram && !write) SCB_CleanDCache_by_Addr(buf, BLOCK_BYTES);
        __DSB();
        cycles += (uint32_t)(DWT->CYCCNT - start);
        if (!ok(status, write ? "write block" : "read block")) {
            rt_kprintf("LOCAL failed pass=%u\n", pass + 1);
            return false;
        }
        if (psram && !write) SCB_InvalidateDCache_by_Addr(buf, BLOCK_BYTES);
        if (write && !ok(swd_mem_read_words(address, verify, WORDS), "verify pattern")) return false;
        if (!same(write ? verify : buf, write ? buf : ref, write ? "write readback" : "read data")) return false;
    }
    uint32_t bytes = passes * BLOCK_BYTES;
    uint32_t us = (uint32_t)(cycles * 1000000ULL / hclk);
    uint32_t rate = (uint32_t)((uint64_t)(bytes / 1024U) * hclk * 100 / cycles);
    rt_kprintf("LOCAL op=%s buf=%s mem=%s passes=%u bytes=%u us=%u KiB/s=%u.%02u verified=%u\n",
               write ? "write" : "read", psram ? "PSRAM" : "SRAM",
               address == FLASH_ADDR ? "Flash" : "SRAM", passes, bytes, us, rate / 100, rate % 100, passes);
    return true;
}

void swd_bench_run(uint32_t hz, unsigned passes)
{
    PORT_SWD_SETUP();
    if (!hz || target.ap_saved) {
        bool restored = restore_target();
        rt_kprintf("LOCAL recovery=%s\n", restored ? "OK" : "FAIL");
        goto off;
    }
    uint32_t hclk = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU);
    uintptr_t ps = (uintptr_t)psram_buf;
    bool valid = HCPU_IS_SRAM_ADDR(internal_buf) && ps >= PSRAM_BASE &&
                 ps + BLOCK_BYTES <= PSRAM_BASE + PSRAM_SIZE && hclk;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    uint32_t before = DWT->CYCCNT;
    rt_thread_mdelay(1);
    valid = valid && DWT->CYCCNT != before;
    rt_kprintf("LOCAL begin hz=%u hclk=%u passes=%u SRAM=%08x PSRAM=%08x\n",
               hz, hclk, passes, (uint32_t)(uintptr_t)internal_buf, (uint32_t)ps);
    if (!valid) rt_kprintf("LOCAL invalid buffer placement or inactive cycle counter\n");
    bool passed = valid && prepare_target() && ptm_swd_local_clock(hz);
    uint32_t *buffers[] = { internal_buf, psram_buf };
    for (unsigned i = 0; passed && i < 2; ++i)
        passed = run_case(buffers[i], FLASH_ADDR, false, passes, hclk) &&
                 run_case(buffers[i], RAM_ADDR, false, passes, hclk);
    for (unsigned i = 0; passed && i < 2; ++i)
        passed = run_case(buffers[i], RAM_ADDR, true, passes, hclk);
    /* Confirm the last fast write from a second, independently clocked read. */
    if (passed)
        passed = ptm_swd_local_clock(SAFE_HZ) &&
                 ok(swd_mem_read_words(RAM_ADDR, verify, WORDS), "slow final pattern") &&
                 same(verify, psram_buf, "slow final pattern");
    bool restored = restore_target();
    rt_kprintf("LOCAL result=%s restored=%u hz=%u passes=%u\n",
               passed && restored ? "PASS" : "FAIL", restored, hz, passes);
off:
    PORT_OFF();
    ptm_swd_selftest_clock(false);
}

static int swd_bench(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "restore") == 0) return swd_bench_submit(0, 1) ? 0 : -1;
    if (argc == 3) {
        char *end_hz, *end_count;
        unsigned long mhz = strtoul(argv[1], &end_hz, 10);
        unsigned long passes = strtoul(argv[2], &end_count, 10);
        if (!*end_hz && !*end_count && mhz >= 1 && mhz <= 80 && passes >= 1 && passes <= 4096) {
            if (swd_bench_submit((uint32_t)mhz * 1000000U, (unsigned)passes)) return 0;
            rt_kprintf("LOCAL busy\n");
            return -1;
        }
    }
    rt_kprintf("swd_bench <SWCLK MHz 1..80> <4KiB passes 1..4096> or swd_bench restore\n");
    return -1;
}
MSH_CMD_EXPORT(swd_bench, Onboard SWD transfer benchmark for Air32);
