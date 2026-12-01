#ifndef PROBE_DAP_CONFIG_H
#define PROBE_DAP_CONFIG_H

#include "bf0_hal.h"
#include "rtthread.h"
#include "ptm_swd.h"

#define CPU_CLOCK           240000000U
#define IO_PORT_WRITE_CYCLES 2U
#define DAP_SWD             1
#define DAP_JTAG            0
#define DAP_DEFAULT_PORT    1U
#define DAP_DEFAULT_SWJ_CLOCK 100000U
#define DAP_PACKET_SIZE     512U
#define DAP_PACKET_COUNT    4U
#define SWO_UART            0
#define SWO_MANCHESTER      0
#define SWO_STREAM          0
#define TIMESTAMP_CLOCK     0U
#define DAP_UART            0
#define DAP_UART_USB_COM_PORT 0

/* USB provides the vendor, product and probe serial strings. The target is removable. */
#define DAP_GetVendorString(s)               0U
#define DAP_GetProductString(s)              0U
#define DAP_GetSerNumString(s)               0U
#define DAP_GetTargetDeviceVendorString(s)   0U
#define DAP_GetTargetDeviceNameString(s)     0U
#define DAP_GetTargetBoardVendorString(s)    0U
#define DAP_GetTargetBoardNameString(s)      0U
#define DAP_GetProductFirmwareVersionString(s) 0U

static inline void PORT_SWD_SETUP(void)
{
    hwp_ptm1->DOCR = SWCLK_MASK;
    hwp_ptm1->DOSR = SWDIO_MASK;
    hwp_ptm1->DOESR = SWCLK_MASK | SWDIO_MASK;
}
static inline void PORT_OFF(void) { hwp_ptm1->DOECR = SWCLK_MASK | SWDIO_MASK; }
static inline void PIN_SWCLK_TCK_SET(void) { hwp_ptm1->DOSR = SWCLK_MASK; }
static inline void PIN_SWCLK_TCK_CLR(void) { hwp_ptm1->DOCR = SWCLK_MASK; }
static inline void PIN_SWDIO_TMS_SET(void) { hwp_ptm1->DOSR = SWDIO_MASK; }
static inline void PIN_SWDIO_TMS_CLR(void) { hwp_ptm1->DOCR = SWDIO_MASK; }
static inline void PIN_SWDIO_OUT_ENABLE(void) { hwp_ptm1->DOESR = SWDIO_MASK; }
static inline void PIN_SWDIO_OUT_DISABLE(void) { hwp_ptm1->DOECR = SWDIO_MASK; }
static inline uint32_t PIN_SWCLK_TCK_IN(void) { return HAL_GPIO_ReadPin(hwp_gpio1, 53); }
static inline uint32_t PIN_SWDIO_TMS_IN(void) { return HAL_GPIO_ReadPin(hwp_gpio1, 52); }

/* Three-wire connector. Reset is externally deasserted, no JTAG or status LEDs. */
#define PIN_TDI_OUT(v)      ((void)0)
#define PIN_nTRST_OUT(v)    ((void)0)
#define PIN_nRESET_OUT(v)   ((void)0)
#define PIN_TDI_IN()        0U
#define PIN_TDO_IN()        0U
#define PIN_nTRST_IN()      1U
#define PIN_nRESET_IN()     1U
#define LED_CONNECTED_OUT(v) ((void)0)
#define LED_RUNNING_OUT(v)  ((void)0)
#define RESET_TARGET()      0U
#define TIMESTAMP_GET()     rt_tick_get()
#define DAP_SETUP()         ((void)0)

#endif
