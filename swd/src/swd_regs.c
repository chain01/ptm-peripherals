#include "DAP_config.h"
#include "DAP.h"
#include "swd_regs.h"

static uint8_t transfer(uint32_t request, uint32_t *value)
{
    uint8_t status;
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        status = SWD_Transfer(request, value);
        if (status != DAP_TRANSFER_WAIT) return status;
    }
    return DAP_TRANSFER_WAIT;
}

uint8_t swd_dp_read(uint8_t offset, uint32_t *value)
{
    if (offset & ~0x0cU) return DAP_TRANSFER_ERROR;
    return transfer(DAP_TRANSFER_RnW | offset, value);
}

uint8_t swd_dp_write(uint8_t offset, uint32_t value)
{
    if (offset & ~0x0cU) return DAP_TRANSFER_ERROR;
    return transfer(offset, &value);
}

static uint8_t access_ap(uint8_t apsel, uint8_t offset, bool read, uint32_t *value)
{
    if (offset & 3U) return DAP_TRANSFER_ERROR;
    uint8_t status = swd_dp_write(DP_SELECT, ((uint32_t)apsel << 24) | (offset & 0xf0U));
    if (status != DAP_TRANSFER_OK) return status;
    uint8_t request = DAP_TRANSFER_APnDP | (offset & 0x0cU);
    status = transfer(read ? request | DAP_TRANSFER_RnW : request, read ? NULL : value);
    if (status != DAP_TRANSFER_OK) return status;
    /* AP reads are posted. For a write, this barrier also surfaces bus faults. */
    return swd_dp_read(DP_RDBUFF, read ? value : NULL);
}

uint8_t swd_ap_read(uint8_t apsel, uint8_t offset, uint32_t *value)
{
    return access_ap(apsel, offset, true, value);
}

uint8_t swd_ap_write(uint8_t apsel, uint8_t offset, uint32_t value)
{
    return access_ap(apsel, offset, false, &value);
}

static uint8_t mem_block(uint32_t address, uint32_t *dst, const uint32_t *src, size_t words)
{
    if (!words) return DAP_TRANSFER_OK;
    if ((!dst && !src) || (address & 3U) || words - 1 > (UINT32_MAX - address) / 4)
        return DAP_TRANSFER_ERROR;

    const uint8_t drw = DAP_TRANSFER_APnDP | 12;
    uint32_t value;
    uint8_t status = swd_dp_write(DP_SELECT, 0);
    while (words && status == DAP_TRANSFER_OK) {
        size_t n = (1024U - (address & 1023U)) / 4;
        if (n > words) n = words;
        status = transfer(DAP_TRANSFER_APnDP | 4, &address);  /* AP TAR */
        if (status != DAP_TRANSFER_OK) break;
        if (dst) {
            status = transfer(drw | DAP_TRANSFER_RnW, NULL);  /* prime posted read */
            for (size_t i = 1; i < n && status == DAP_TRANSFER_OK; ++i)
                status = transfer(drw | DAP_TRANSFER_RnW, dst++);
            if (status == DAP_TRANSFER_OK) status = swd_dp_read(DP_RDBUFF, dst++);
        } else {
            for (size_t i = 0; i < n && status == DAP_TRANSFER_OK; ++i) {
                value = *src++;
                status = transfer(drw, &value);
            }
            if (status == DAP_TRANSFER_OK) status = swd_dp_read(DP_RDBUFF, &value);
        }
        words -= n;
        address += 4U * n;
    }
    if (status != DAP_TRANSFER_OK) return status;
    status = swd_dp_read(DP_CTRL_STAT, &value);
    /* STICKYORUN, STICKYERR and WDATAERR also cover posted write failures. */
    if (status == DAP_TRANSFER_OK && (value & 0xa2U)) return DAP_TRANSFER_FAULT;
    return status;
}

uint8_t swd_mem_read_words(uint32_t address, uint32_t *dst, size_t words)
{
    return mem_block(address, dst, NULL, words);
}

uint8_t swd_mem_write_words(uint32_t address, const uint32_t *src, size_t words)
{
    return mem_block(address, NULL, src, words);
}
