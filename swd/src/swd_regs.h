#ifndef SWD_REGS_H
#define SWD_REGS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ADIv5 helpers. Return the CMSIS-DAP transfer status (1 = OK). DP offsets
 * are 0, 4, 8 or 12 in the selected bank. AP offsets include the bank, e.g.
 * 0xfc for IDR. AP operations select DP bank 0 and complete through RDBUFF. */
uint8_t swd_dp_read(uint8_t offset, uint32_t *value);
uint8_t swd_dp_write(uint8_t offset, uint32_t value);
uint8_t swd_ap_read(uint8_t apsel, uint8_t offset, uint32_t *value);
uint8_t swd_ap_write(uint8_t apsel, uint8_t offset, uint32_t value);
bool swd_link_power_up(uint32_t *dpidr, uint32_t *ctrl);
/* AP0 must be configured for 32-bit single address increment. These complete
 * posted accesses before returning and reload TAR at each 1 KiB boundary. */
uint8_t swd_mem_read_words(uint32_t address, uint32_t *dst, size_t words);
uint8_t swd_mem_write_words(uint32_t address, const uint32_t *src, size_t words);
#endif
