/*
 * Firmware update over Ethernet (WIZnet W5100S).
 *
 * The application asks for it by writing an eth_dfu_params_t block at
 * ETH_DFU_PARAMS_ADDR (no-init RAM, preserved across soft reset) and
 * DFU_MAGIC_ETH_RESET to GPREGRET, then resetting. The bootloader brings up
 * the W5100S with that network config and listens on a TCP port. The TCP
 * stream carries the same SLIP/HCI protocol as USB serial DFU, either directly
 * (tools/eth_dfu_upload.py: adafruit-nrfutil over TCP) or inside a WebSocket
 * (browser tools; left out with ETHERNET_DFU_WEBSOCKET=0). Only application
 * images are accepted. See docs/ethernet-dfu.md.
 */
#ifndef ETH_DFU_H_
#define ETH_DFU_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef ETHERNET_DFU

#define DFU_MAGIC_ETH_RESET   0x45  // 'E'

// String embedded in this bootloader's flash so the application can check that
// Ethernet DFU is supported before requesting it. The linker script places it
// right after the vector table; the application only looks in the first 1 KB of
// the bootloader (see linker/nrf_common.ld)
#define ETH_DFU_MARKER        "OTAFIX-ETHDFU-1"

// Its own no-init RAM region (ETH_PARAMS in linker/nrf52840.ld), after the
// bond data the BLE DFU service keeps at 0x20007F80 (62 bytes)
#define ETH_DFU_PARAMS_ADDR   0x20007FC0UL
#define ETH_DFU_PARAMS_MAGIC  0x44485445UL  // "ETHD"

typedef struct __attribute__((packed)) {
  uint32_t magic;     // ETH_DFU_PARAMS_MAGIC
  uint8_t  ip[4];
  uint8_t  netmask[4];
  uint8_t  gateway[4];
  uint8_t  mac[6];
  uint16_t port;      // TCP listen port
  uint32_t check;     // ~(sum of all preceding bytes)
} eth_dfu_params_t;

// Copy of the parameter block kept in the bootloader settings page (flash)
// from just before the application is erased until a new one is valid, so an
// update interrupted by a power loss can be retried over Ethernet.
typedef struct {
  eth_dfu_params_t params;
  uint32_t crc;       // crc16 of params
} eth_dfu_saved_t;

// True if the application left a valid parameter block
bool eth_dfu_params_valid(void);

// Forget the parameter block (so a later reset does not re-enter Ethernet DFU)
void eth_dfu_params_clear(void);

// Fill the copy for the settings page with the parameter block, if Ethernet
// DFU is the active transport (left as it is otherwise)
void eth_dfu_params_backup(eth_dfu_saved_t *saved);

// True if there is a valid parameter block, after bringing it back from the
// settings page if the one in RAM was lost (power loss)
bool eth_dfu_params_restore(void);

// Power up and configure the W5100S and start listening. False if no chip found.
bool eth_dfu_init(void);

// Close the socket before leaving the bootloader
void eth_dfu_teardown(void);

// True while Ethernet DFU is the active transport
bool eth_dfu_active(void);

// Poll the socket: feed received bytes to SLIP, flush pending TX
void eth_dfu_task(void);

// Queue one byte for transmission (used by the SLIP layer)
uint32_t eth_dfu_put(uint8_t ch);

// hci_slip.c: feed received bytes to the SLIP layer; returns how many were consumed
uint16_t hci_slip_rx_feed(uint8_t const *buf, uint16_t len);

#endif // ETHERNET_DFU

#endif
