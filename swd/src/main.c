#include "DAP_config.h"
#include "DAP.h"
#include "swd_regs.h"

enum {
    AP_CSW = 0, AP_TAR = 4, AP_DRW = 12, AP_IDR = 0xfc,
    POWER_REQUEST = (1U << 28) | (1U << 30),
    POWER_ACK = (1U << 29) | (1U << 31)
};
#define CPUID_ADDR 0xe000ed00U

static bool check(uint8_t status, const char *operation)
{
    if (status == DAP_TRANSFER_OK) return true;
    rt_kprintf("SWD: %s failed, status=0x%x (2=WAIT 4=FAULT 8=protocol/parity)\n", operation, status);
    return false;
}

bool swd_link_power_up(uint32_t *dpidr, uint32_t *ctrl)
{
    ptm_swd_line_reset();
    if (!ptm_swd_sequence_ok()) {
        rt_kprintf("SWD: activation sequence failed\n");
        return false;
    }
    if (!check(swd_dp_read(DP_IDCODE, dpidr), "DP DPIDR")) return false;
    if (!(*dpidr & 1U) || *dpidr == UINT32_MAX) {
        rt_kprintf("SWD: unexpected DPIDR 0x%08x\n", *dpidr);
        return false;
    }
    rt_kprintf("SWD: ACK=OK DPIDR=0x%08x parity=OK\n", *dpidr);
    if (!check(swd_dp_write(DP_ABORT, 0x1e), "DP clear sticky errors") ||
        !check(swd_dp_write(DP_SELECT, 0), "DP bank 0") ||
        !check(swd_dp_write(DP_CTRL_STAT, POWER_REQUEST), "DP power request")) return false;
    for (unsigned poll = 0; poll < 100; ++poll) {
        if (!check(swd_dp_read(DP_CTRL_STAT, ctrl), "DP CTRL/STAT")) return false;
        if ((*ctrl & POWER_ACK) == POWER_ACK) return true;
        rt_thread_mdelay(1);
    }
    rt_kprintf("SWD: power-up timed out, CTRL/STAT=0x%08x\n", *ctrl);
    return false;
}

static void read_air32(void)
{
    uint32_t dpidr, ctrl, apidr, csw, tar, cpuid;
    if (!swd_link_power_up(&dpidr, &ctrl)) return;
    if (!check(swd_ap_read(0, AP_IDR, &apidr), "AP0 IDR") ||
        !check(swd_ap_read(0, AP_CSW, &csw), "AP CSW")) return;
    /* Preserve the AHB-AP implementation bits, select a privileged word
     * transfer, and disable address increment for this single register. */
    uint32_t word_csw = (csw & ~0x37U) | (1U << 25) | 2U;
    if (!check(swd_ap_write(0, AP_CSW, word_csw), "AP CSW word access") ||
        !check(swd_ap_write(0, AP_TAR, CPUID_ADDR), "AP TAR write") ||
        !check(swd_ap_read(0, AP_TAR, &tar), "AP TAR readback")) return;
    if (tar != CPUID_ADDR) {
        rt_kprintf("SWD: AP TAR readback mismatch, got 0x%08x\n", tar);
        return;
    }
    if (!check(swd_ap_read(0, AP_DRW, &cpuid), "AP DRW CPUID")) return;
    if ((cpuid >> 24) != 0x41 || ((cpuid >> 4) & 0xfffU) != 0xc23) {
        rt_kprintf("MEM-AP: unexpected Air32 Cortex-M3 CPUID at 0x%08x: 0x%08x\n", tar, cpuid);
        return;
    }
    rt_kprintf("MEM-AP: AP0.IDR=0x%08x CTRL/STAT=0x%08x CPUID[0x%08x]=0x%08x\n",
               apidr, ctrl, tar, cpuid);
}

void air32_probe(void)
{
    /* The USB host may have been testing a clock faster than the target accepts. */
    ptm_swd_selftest_clock(true);
    PORT_SWD_SETUP();
    read_air32();
    PORT_OFF();
    ptm_swd_selftest_clock(false);
}

int main(void)
{
    if (!ptm_swd_init()) {
        rt_kprintf("SWD: PTM setup failed\n");
        return -1;
    }
    DAP_Setup();
    DAP_Data.transfer.idle_cycles = 8;
    air32_probe();
    dap_usb_run();
    return 0;
}
