#ifndef DAP_PACKET_H
#define DAP_PACKET_H
#include <stddef.h>
#include <stdint.h>
size_t dap_process_packet(const uint8_t *request, size_t length, uint8_t *reply);
#endif
