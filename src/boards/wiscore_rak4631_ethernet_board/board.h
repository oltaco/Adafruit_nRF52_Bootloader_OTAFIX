/*
 * RAK4631 with a RAK13800 (WIZnet W5100S) Ethernet module.
 * Same as wiscore_rak4631_board, plus the pins used by Ethernet DFU.
 */
#ifndef _WISCORE_RAK4631_ETHERNET_BOARD_H
#define _WISCORE_RAK4631_ETHERNET_BOARD_H

#include "../wiscore_rak4631_board/board.h"

/*------------------------------------------------------------------*/
/* Ethernet DFU (RAK13800 in WisBlock slot A/B)
 *------------------------------------------------------------------*/
#define ETH_PIN_POWER_EN      _PINNUM(1, 2)   // WB_IO2: WisBlock slot power switch
#define ETH_PIN_RESET         _PINNUM(0, 21)
#define ETH_PIN_CS            _PINNUM(0, 26)
#define ETH_PIN_SCK           _PINNUM(0, 3)
#define ETH_PIN_MOSI          _PINNUM(0, 30)
#define ETH_PIN_MISO          _PINNUM(0, 29)

#endif
