#ifndef PTM_SWD_H
#define PTM_SWD_H

#include <stdbool.h>
#include <stdint.h>

#define SWDIO_MASK (1u << 0)  /* PTM1_CH0 = PA52 = J3-37 */
#define SWCLK_MASK (1u << 1)  /* PTM1_CH1 = PA53 = J3-38 */

bool ptm_swd_init(void);
bool ptm_swd_clock(uint32_t requested_hz);
bool ptm_swd_local_clock(uint32_t hz);
void ptm_swd_selftest_clock(bool active);
void ptm_swd_line_reset(void);
bool ptm_swd_sequence_ok(void);
void air32_probe(void);
void dap_usb_run(void);

#endif
