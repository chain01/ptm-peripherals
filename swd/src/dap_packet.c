#include "DAP_config.h"
#include "DAP.h"
#include "dap_packet.h"
#include <string.h>

/* The Arm command engine assumes a complete request and sufficient response
 * storage. Check both lengths before dispatching a USB packet to that engine. */
static bool valid_transfer(const uint8_t *p, size_t len)
{
    if (len < 3) return false;
    size_t used = 3, reply = 3;
    for (unsigned i = 0; i < p[2]; ++i) {
        if (used >= len) return false;
        uint8_t req = p[used++];
        if (req & 0xc0U) return false;  /* timestamps are not advertised */
        if (req & DAP_TRANSFER_RnW) {
            if (req & DAP_TRANSFER_MATCH_MASK) return false;
            if (req & DAP_TRANSFER_MATCH_VALUE) used += 4;
            else reply += 4;
        } else {
            if (req & DAP_TRANSFER_MATCH_VALUE) return false;
            used += 4;
        }
    }
    return used <= len && reply <= DAP_PACKET_SIZE;
}

static bool valid_sequence(const uint8_t *p, size_t len)
{
    if (len < 2) return false;
    size_t pos = 2, reply = 2;
    for (unsigned i = 0; i < p[1]; ++i) {
        if (pos >= len) return false;
        unsigned info = p[pos++];
        unsigned bits = info & SWD_SEQUENCE_CLK;
        unsigned bytes = ((bits ? bits : 64) + 7) / 8;
        if (info & SWD_SEQUENCE_DIN) reply += bytes;
        else pos += bytes;
    }
    return pos <= len && reply <= DAP_PACKET_SIZE;
}

static bool valid_packet(const uint8_t *p, size_t len)
{
    if (!len || len > DAP_PACKET_SIZE) return false;
    switch (p[0]) {
    case ID_DAP_Info:
    case ID_DAP_Connect:
    case ID_DAP_SWD_Configure: return len >= 2;
    case ID_DAP_Disconnect:
    case ID_DAP_ResetTarget: return true;
    case ID_DAP_HostStatus:
    case ID_DAP_Delay: return len >= 3;
    case ID_DAP_SWJ_Clock: return len >= 5;
    case ID_DAP_TransferConfigure:
    case ID_DAP_WriteABORT: return len >= 6;
    case ID_DAP_SWJ_Pins: return len >= 7;
    case ID_DAP_SWJ_Sequence:
        return len >= 2 && len >= 2U + ((p[1] ? p[1] : 256U) + 7U) / 8U;
    case ID_DAP_SWD_Sequence: return valid_sequence(p, len);
    case ID_DAP_Transfer: return valid_transfer(p, len);
    case ID_DAP_TransferBlock: {
        if (len < 5 || (p[4] & 0xf0U)) return false;
        unsigned count = p[2] | ((unsigned)p[3] << 8);
        return (p[4] & DAP_TRANSFER_RnW) ? 4U + 4U * count <= DAP_PACKET_SIZE
                                         : 5U + 4U * count <= len;
    }
    default: return false;
    }
}

size_t dap_process_packet(const uint8_t *p, size_t len, uint8_t *reply)
{
    if (!valid_packet(p, len)) {
        reply[0] = ID_DAP_Invalid;
        return 1;
    }
    reply[0] = p[0];
    if (p[0] == ID_DAP_SWJ_Clock) {
        uint32_t hz;
        memcpy(&hz, p + 1, 4);
        reply[1] = ptm_swd_clock(hz) ? DAP_OK : DAP_ERROR;
        return 2;
    }
    if (p[0] == ID_DAP_Delay) {
        unsigned us = p[1] | ((unsigned)p[2] << 8);
        if (us) HAL_Delay_us(us);
        reply[1] = DAP_OK;
        return 2;
    }
    if (p[0] == ID_DAP_WriteABORT) {
        uint32_t value;
        memcpy(&value, p + 2, 4);
        reply[1] = DAP_Data.debug_port == DAP_PORT_SWD &&
                   SWD_Transfer(DP_ABORT, &value) == DAP_TRANSFER_OK ? DAP_OK : DAP_ERROR;
        return 2;
    }
    (void)ptm_swd_sequence_ok();
    size_t n = (uint16_t)DAP_ProcessCommand(p, reply);
    if (p[0] == ID_DAP_Info && p[1] == DAP_ID_CAPABILITIES)
        reply[2] &= ~(1U << 4); /* DAP_ExecuteCommands / DAP_QueueCommands are not implemented. */
    if ((p[0] == ID_DAP_SWD_Sequence || p[0] == ID_DAP_SWJ_Sequence) && !ptm_swd_sequence_ok())
        reply[1] = DAP_ERROR;
    return n;
}
