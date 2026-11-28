/*
 * Firmware update over Ethernet (WIZnet W5100S). See eth_dfu.h.
 *
 * Minimal driver: one TCP socket (socket 0) on the W5100S hardware TCP/IP
 * stack, carrying the existing SLIP/HCI serial DFU protocol, either directly
 * (adafruit-nrfutil over a TCP socket) or inside a WebSocket (browser tools,
 * which cannot open raw TCP connections). The first byte tells them apart.
 */
#ifdef ETHERNET_DFU

#include <string.h>
#include "nrf.h"
#include "nrf_gpio.h"
#include "nrfx.h"
#include "boards.h"
#include "nrf_error.h"
#include "crc16.h"
#include "bootloader.h"
#include "bootloader_settings.h"
#include "eth_dfu.h"

//--------------------------------------------------------------------+
// W5100S registers (SPI frame: op, addr hi, addr lo, data)
//--------------------------------------------------------------------+
#define W_OP_WRITE    0xF0
#define W_OP_READ     0x0F

#define W_MR          0x0000
#define W_GAR         0x0001
#define W_SUBR        0x0005
#define W_SHAR        0x0009
#define W_SIPR        0x000F
#define W_VERSIONR    0x0080
#define W5100S_VERSION 0x51

#define S0_BASE       0x0400
#define Sn_MR         (S0_BASE + 0x00)
#define Sn_CR         (S0_BASE + 0x01)
#define Sn_IR         (S0_BASE + 0x02)
#define Sn_SR         (S0_BASE + 0x03)
#define Sn_PORT       (S0_BASE + 0x04)
#define Sn_TX_FSR     (S0_BASE + 0x20)
#define Sn_TX_WR      (S0_BASE + 0x24)
#define Sn_RX_RSR     (S0_BASE + 0x26)
#define Sn_RX_RD      (S0_BASE + 0x28)

#define SN_MR_TCP_ND  0x21  // TCP, no delayed ACK
#define CR_OPEN       0x01
#define CR_LISTEN     0x02
#define CR_DISCON     0x08
#define CR_CLOSE      0x10
#define CR_SEND       0x20
#define CR_RECV       0x40

#define IR_TIMEOUT     0x08
#define IR_SEND_OK     0x10

#define SR_CLOSED     0x00
#define SR_INIT       0x13
#define SR_LISTEN     0x14
#define SR_ESTABLISHED 0x17
#define SR_CLOSE_WAIT 0x1C

#define TX_BASE       0x4000  // socket 0 buffers, 2KB each (reset default)
#define RX_BASE       0x6000
#define BUF_MASK      0x07FF
#define BUF_SIZE      0x0800

#define SLIP_END      0xC0

// Timing is based on board_millis() (SysTick): the app_timer RTC only runs
// while a timer is active, i.e. not after the DFU startup timer has expired.

// After the host disconnects mid-update, give the DFU state machine this long
// to finish before resetting (the app area is then invalid, so the bootloader
// comes back into Ethernet DFU for a clean retry).
#define DISCONNECT_RESET_MS   2000
// Same when the host goes silent mid-update without closing the connection
// (crashed, cable pulled). Must be longer than the blocking flash erase.
#define IDLE_RESET_MS         60000
// A connection that sends nothing for this long before the update has started
// is hung up, so it can't keep the only socket busy
#define CONNECT_IDLE_MS       30000
// Socket stuck in a transient state (half-done handshake or close): start over
#define TRANSIENT_MS          5000
// Give up waiting for the previous SEND to complete
#define SEND_TIMEOUT_MS       1000
// Max polls of Sn_CR for a command to be accepted (well over 100 ms)
#define CMD_POLL_MAX          20000
// Slot power cycles tried on a chip that does not answer, and how long off
#define POWER_CYCLES          3
#define POWER_OFF_MS          100

static bool _active;
// What the current connection speaks, decided by its first byte
enum { CONN_NEW, CONN_SLIP, CONN_WS_HANDSHAKE, CONN_WS, CONN_CLOSING };
static uint8_t _conn;
static uint32_t _stable_ms;   // last time the socket was listening or connected
static uint32_t _last_rx_ms;  // last time data was taken from a connection (or there was none)
static bool _tx_busy;         // SEND issued, completion not seen yet
static uint32_t _tx_ms;
static uint8_t _tx_buf[128];
static uint16_t _tx_len;

#define PARAMS ((eth_dfu_params_t *) ETH_DFU_PARAMS_ADDR)

//--------------------------------------------------------------------+
// Parameter block from the application
//--------------------------------------------------------------------+
static uint32_t params_check(eth_dfu_params_t const *p) {
  uint32_t sum = 0;
  uint8_t const *b = (uint8_t const *) p;
  for (uint32_t i = 0; i < offsetof(eth_dfu_params_t, check); i++) sum += b[i];
  return ~sum;
}

// Found by the application in the bootloader flash (see ETH_DFU_MARKER).
// Nothing refers to it: "used" keeps it in the object file and the KEEP() of
// its section in linker/nrf_common.ld keeps it through --gc-sections.
__attribute__((used, section(".eth_dfu_marker")))
const char eth_dfu_marker[] = ETH_DFU_MARKER;

bool eth_dfu_params_valid(void) {
  return PARAMS->magic == ETH_DFU_PARAMS_MAGIC && PARAMS->check == params_check(PARAMS) && PARAMS->port != 0;
}

void eth_dfu_params_clear(void) {
  PARAMS->magic = 0;
}

static uint32_t saved_crc(eth_dfu_params_t const *p) {
  return crc16_compute((uint8_t const *) p, sizeof(*p), NULL);
}

void eth_dfu_params_backup(eth_dfu_saved_t *saved) {
  if (!_active) return;
  saved->params = *PARAMS;
  saved->crc = saved_crc(PARAMS);
}

bool eth_dfu_params_restore(void) {
  if (eth_dfu_params_valid()) return true;

  bootloader_settings_t const *settings;
  bootloader_util_settings_get(&settings);
  eth_dfu_saved_t const *saved = &settings->eth;
  if (saved->params.magic != ETH_DFU_PARAMS_MAGIC || saved->crc != saved_crc(&saved->params)) return false;

  *PARAMS = saved->params;
  return eth_dfu_params_valid();
}

//--------------------------------------------------------------------+
// SPI (legacy SPI0 peripheral, byte at a time; plenty for DFU)
//--------------------------------------------------------------------+
static uint8_t spi_xfer(uint8_t b) {
  NRF_SPI0->EVENTS_READY = 0;
  NRF_SPI0->TXD = b;
  while (!NRF_SPI0->EVENTS_READY) {}
  return (uint8_t) NRF_SPI0->RXD;
}

static uint8_t w_rw(uint8_t op, uint16_t addr, uint8_t data) {
  nrf_gpio_pin_clear(ETH_PIN_CS);
  spi_xfer(op);
  spi_xfer(addr >> 8);
  spi_xfer(addr & 0xFF);
  uint8_t r = spi_xfer(data);
  nrf_gpio_pin_set(ETH_PIN_CS);
  return r;
}

static inline void w_write(uint16_t addr, uint8_t data) { w_rw(W_OP_WRITE, addr, data); }
static inline uint8_t w_read(uint16_t addr) { return w_rw(W_OP_READ, addr, 0); }

static void w_write_buf(uint16_t addr, uint8_t const *buf, uint16_t len) {
  for (uint16_t i = 0; i < len; i++) w_write(addr + i, buf[i]);
}

static uint16_t w_read16(uint16_t addr) {
  return (uint16_t) ((w_read(addr) << 8) | w_read(addr + 1));
}

static void w_write16(uint16_t addr, uint16_t v) {
  w_write(addr, v >> 8);
  w_write(addr + 1, v & 0xFF);
}

// 16-bit counters can change between the two byte reads: read until stable
// (bounded, in case the chip stops answering and MISO floats)
static uint16_t w_read16_stable(uint16_t addr) {
  uint16_t prev = w_read16(addr), v = prev;
  for (int i = 0; i < 8 && (v = w_read16(addr)) != prev; i++) prev = v;
  return v;
}

// False if the chip does not take the command (absent, unpowered or wedged)
static bool sock_cmd(uint8_t cmd) {
  w_write(Sn_CR, cmd);
  for (uint32_t i = 0; i < CMD_POLL_MAX; i++) {
    if (!w_read(Sn_CR)) return true;
  }
  return false;
}

// The chip stopped responding while in DFU mode: start over. eth_dfu_init()
// runs again if an update is still needed and falls back if the chip is gone.
static void chip_failed(void) {
  NVIC_SystemReset();
}

static bool sock_listen(void) {
  if (!sock_cmd(CR_CLOSE)) return false;
  w_write(Sn_IR, 0xFF);
  w_write(Sn_MR, SN_MR_TCP_ND);
  w_write16(Sn_PORT, PARAMS->port);
  if (!sock_cmd(CR_OPEN)) return false;
  if (w_read(Sn_SR) == SR_INIT && !sock_cmd(CR_LISTEN)) return false;
  _conn = CONN_NEW;
  _tx_busy = false;
  _tx_len = 0;
  _stable_ms = _last_rx_ms = board_millis();
  return true;
}

// Software reset, then check that it really is a W5100S
static bool chip_probe(void) {
  w_write(W_MR, 0x80);
  for (int i = 0; i < 20 && (w_read(W_MR) & 0x80); i++) NRFX_DELAY_MS(1);
  return w_read(W_VERSIONR) == W5100S_VERSION;
}

static void spi_release(void) {
  NRF_SPI0->ENABLE = 0;
  NRF_SPI0->PSEL.SCK = NRF_SPI0->PSEL.MOSI = NRF_SPI0->PSEL.MISO = 0xFFFFFFFFUL;
}

//--------------------------------------------------------------------+
// Public API
//--------------------------------------------------------------------+
// Keep the WisBlock slot (the Ethernet module) powered in every bootloader
// mode, like the application does: with the module off, a PoE-fed board draws
// too little for the PoE supply to stay on. Called from board_init(). The pin
// is also left out of board_teardown(), so the slot stays powered across the
// jump to the application.
void board_init2(void) {
  nrf_gpio_pin_set(ETH_PIN_POWER_EN);
  nrf_gpio_cfg_output(ETH_PIN_POWER_EN);
}

bool eth_dfu_init(void) {
  nrf_gpio_pin_set(ETH_PIN_POWER_EN);
  nrf_gpio_cfg_output(ETH_PIN_POWER_EN);
  nrf_gpio_pin_set(ETH_PIN_CS);
  nrf_gpio_cfg_output(ETH_PIN_CS);
  nrf_gpio_pin_set(ETH_PIN_RESET);
  nrf_gpio_cfg_output(ETH_PIN_RESET);

  // SCK needs its input buffer connected for the SPI peripheral to work
  nrf_gpio_pin_clear(ETH_PIN_SCK);
  nrf_gpio_cfg(ETH_PIN_SCK, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_CONNECT, NRF_GPIO_PIN_NOPULL,
               NRF_GPIO_PIN_S0S1, NRF_GPIO_PIN_NOSENSE);
  nrf_gpio_cfg_output(ETH_PIN_MOSI);
  // Pull-down: a missing or unpowered chip reads as 0x00, not as noise
  nrf_gpio_cfg_input(ETH_PIN_MISO, NRF_GPIO_PIN_PULLDOWN);
  NRF_SPI0->PSEL.SCK = ETH_PIN_SCK;
  NRF_SPI0->PSEL.MOSI = ETH_PIN_MOSI;
  NRF_SPI0->PSEL.MISO = ETH_PIN_MISO;
  NRF_SPI0->FREQUENCY = SPI_FREQUENCY_FREQUENCY_M8;
  NRF_SPI0->CONFIG = 0;  // mode 0, MSB first
  NRF_SPI0->ENABLE = SPI_ENABLE_ENABLE_Enabled;

  // The chip comes out of its power-on reset by itself; like the application,
  // don't pulse the reset pin unless it does not answer (a hardware reset
  // also drops the PHY link). If that does not bring it back either (latched
  // up, or its supply dipped), switch the slot off and on and start over: this
  // may be the only way left to reach the device.
  bool found = false;
  for (int cycle = 0; ; cycle++) {
    for (int i = 0; i < 3 && !found; i++) {
      NRFX_DELAY_MS(100);  // power-up / PLL lock (the W5100S needs 61 ms after power-on)
      found = chip_probe();
    }
    if (!found) {
      nrf_gpio_pin_clear(ETH_PIN_RESET);
      NRFX_DELAY_MS(2);
      nrf_gpio_pin_set(ETH_PIN_RESET);
      NRFX_DELAY_MS(150);
      found = chip_probe();
    }

    if (found) {
      w_write_buf(W_SHAR, PARAMS->mac, 6);
      w_write_buf(W_SIPR, PARAMS->ip, 4);
      w_write_buf(W_SUBR, PARAMS->netmask, 4);
      w_write_buf(W_GAR, PARAMS->gateway, 4);
      found = sock_listen();
    }
    if (found || cycle == POWER_CYCLES) break;

    // Slot power off and on. The chip's inputs are held low meanwhile, so
    // that it isn't kept half alive through them.
    nrf_gpio_pin_clear(ETH_PIN_CS);
    nrf_gpio_pin_clear(ETH_PIN_RESET);
    nrf_gpio_pin_clear(ETH_PIN_POWER_EN);
    NRFX_DELAY_MS(POWER_OFF_MS);
    nrf_gpio_pin_set(ETH_PIN_POWER_EN);
    nrf_gpio_pin_set(ETH_PIN_RESET);
    nrf_gpio_pin_set(ETH_PIN_CS);
  }

  if (!found) {
    // No (working) Ethernet module: release the pins, leave the slot powered
    spi_release();
    nrf_gpio_cfg_default(ETH_PIN_CS);
    nrf_gpio_cfg_default(ETH_PIN_RESET);
    nrf_gpio_cfg_default(ETH_PIN_SCK);
    nrf_gpio_cfg_default(ETH_PIN_MOSI);
    nrf_gpio_cfg_default(ETH_PIN_MISO);
    return false;
  }

  _active = true;
  return true;
}

static void tx_flush(void);

void eth_dfu_teardown(void) {
  if (!_active) return;
  _active = false;

  if (w_read(Sn_SR) == SR_ESTABLISHED) {
    // Let the last ack out, then close properly (FIN) so the host sees the end
    for (int i = 0; i < 300 && (_tx_len || _tx_busy); i++) {
      tx_flush();
      NRFX_DELAY_MS(1);
    }
    sock_cmd(CR_DISCON);
    for (int i = 0; i < 300 && w_read(Sn_SR) != SR_CLOSED; i++) NRFX_DELAY_MS(1);
  }
  sock_cmd(CR_CLOSE);
  spi_release();  // the pins are put back to default by board_teardown()
}

bool eth_dfu_active(void) {
  return _active;
}

// Copy header + data into the socket's TX buffer and send. Caller checked the free space.
static void tx_send(uint8_t const *hdr, uint16_t hlen, uint8_t const *data, uint16_t len) {
  uint16_t wr = w_read16(Sn_TX_WR);
  for (uint16_t i = 0; i < hlen + len; i++) {
    w_write(TX_BASE + (wr++ & BUF_MASK), i < hlen ? hdr[i] : data[i - hlen]);
  }
  w_write16(Sn_TX_WR, wr);
  if (!sock_cmd(CR_SEND)) chip_failed();
  _tx_busy = true;
  _tx_ms = board_millis();
}

static void tx_flush(void) {
  if (!_tx_len && !_tx_busy) return;
  if (w_read(Sn_SR) != SR_ESTABLISHED) {
    _tx_len = 0;  // nobody to send to
    _tx_busy = false;
    return;
  }

  // The previous SEND must complete before the next one
  if (_tx_busy) {
    uint8_t const ir = w_read(Sn_IR) & (IR_SEND_OK | IR_TIMEOUT);
    if (ir) {
      w_write(Sn_IR, ir);
    } else if (board_millis() - _tx_ms < SEND_TIMEOUT_MS) {
      return;
    }
    _tx_busy = false;
  }

  if (!_tx_len) return;

  // WebSocket: one unmasked binary frame per flush (_tx_buf is < 64 KB)
  uint8_t hdr[4] = { 0x82, (uint8_t) _tx_len, 0, (uint8_t) _tx_len };
  uint16_t hlen = 0;
  if (_conn == CONN_WS) {
    hlen = _tx_len < 126 ? 2 : 4;
    if (hlen == 4) hdr[1] = 126;
  }

  // Not enough room yet: try again on the next poll
  if (w_read16_stable(Sn_TX_FSR) < _tx_len + hlen) return;
  tx_send(hdr, hlen, _tx_buf, _tx_len);
  _tx_len = 0;
}

// Never fails: the SLIP layer has no way to resume after a refused byte. If
// the buffer cannot be flushed the byte is dropped (the host times out and
// the upload has to be run again).
uint32_t eth_dfu_put(uint8_t ch) {
  if (_tx_len == sizeof(_tx_buf)) tx_flush();
  if (_tx_len < sizeof(_tx_buf)) _tx_buf[_tx_len++] = ch;
  return NRF_SUCCESS;
}

// Drop the connection. Nothing more is taken from it (see rx_poll), whatever
// the chip still reports until the close has gone through.
static void hang_up(void) {
  _conn = CONN_CLOSING;
  if (!sock_cmd(CR_DISCON)) chip_failed();
}

#ifndef ETHERNET_DFU_NO_WEBSOCKET
//--------------------------------------------------------------------+
// WebSocket (RFC 6455), server side, just enough for the DFU byte stream.
// Built by default; `make ... ETHERNET_DFU_WEBSOCKET=0` leaves it out.
//--------------------------------------------------------------------+
// Only what the browser tool needs: every data frame is taken as part of the
// byte stream whatever its FIN/RSV bits and opcode (text, binary or
// continuation), pings get no pong, and a close frame just drops the
// connection without a close frame in return.
static char _hs[2048];        // HTTP upgrade request (RAM is plentiful; browser headers can be long)
static uint16_t _hs_len;
static struct {
  uint8_t state;              // 0,1: header bytes; 2,3: 16-bit length; 4: mask; 5: payload
  uint8_t opcode;
  uint8_t mask[4];
  uint8_t mask_len;
  uint16_t len, got;
} _ws;

static inline uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void sha1_block(uint32_t h[5], uint8_t const *blk) {
  uint32_t w[80];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t) blk[i*4] << 24) | ((uint32_t) blk[i*4+1] << 16) | ((uint32_t) blk[i*4+2] << 8) | blk[i*4+3];
  }
  for (int i = 16; i < 80; i++) w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
    else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
    else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
    else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
    uint32_t t = rol(a, 5) + f + e + k + w[i];
    e = d; d = c; c = rol(b, 30); b = a; a = t;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

// Sec-WebSocket-Accept: base64(sha1(key + GUID)). The key is always 24 chars,
// so the input is 60 bytes: exactly two SHA-1 blocks after padding.
static void ws_accept(char const *key, char out[29]) {
  uint8_t blk[128] = { 0 };
  memcpy(blk, key, 24);
  memcpy(blk + 24, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
  blk[60] = 0x80;
  blk[126] = (60 * 8) >> 8;
  blk[127] = (60 * 8) & 0xFF;
  uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
  sha1_block(h, blk);
  sha1_block(h, blk + 64);

  static char const b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  uint8_t dg[21];
  for (int i = 0; i < 20; i++) dg[i] = h[i / 4] >> (24 - 8 * (i % 4));
  dg[20] = 0;
  for (int i = 0, o = 0; i < 21; i += 3) {
    uint32_t v = (dg[i] << 16) | (dg[i+1] << 8) | dg[i+2];
    for (int j = 18; j >= 0; j -= 6) out[o++] = b64[(v >> j) & 63];
  }
  out[27] = '=';
  out[28] = 0;
}

// Value of request header `name` (lowercase, with the colon), or NULL
static char const *hs_header(char const *name) {
  size_t const n = strlen(name);
  for (char const *p = _hs; *p; p++) {
    if (p != _hs && p[-1] != '\n') continue;
    size_t i = 0;
    while (i < n && (p[i] | 0x20) == name[i]) i++;  // ASCII case-insensitive
    if (i == n) {
      p += n;
      while (*p == ' ') p++;
      return p;
    }
  }
  return NULL;
}

// Like the firmware: browser pages only from localhost (http or https, any
// port), so a random web site can't push firmware. No Origin header: not a
// browser, allowed.
static bool origin_allowed(char const *o) {
  static char const *const local[] = { "localhost", "127.0.0.1", "[::1]" };
  if (!o) return true;
  if (memcmp(o, "http", 4)) return false;
  o += (o[4] == 's') ? 5 : 4;
  if (memcmp(o, "://", 3)) return false;
  o += 3;
  for (int i = 0; i < 3; i++) {
    size_t const n = strlen(local[i]);
    if (!memcmp(o, local[i], n) && (o[n] == ':' || o[n] == '\r')) return true;
  }
  return false;
}

// Collect the HTTP upgrade request; answer it once complete
static uint16_t ws_handshake(uint8_t const *buf, uint16_t n) {
  // The margin keeps the fixed-length looks at a header value (key, origin)
  // inside the buffer even when the value is cut short
  if (_hs_len + n >= sizeof(_hs) - 32) {
    hang_up();  // request too large
    return 0;
  }
  memcpy(_hs + _hs_len, buf, n);
  // Complete once the blank line ending the headers has arrived. It can only
  // be in what has just been added (or straddle it). A client must not send
  // anything after it before it gets our answer: if one does, what came with
  // it in this read is dropped.
  uint16_t i = _hs_len < 3 ? 0 : _hs_len - 3;
  _hs_len += n;
  while (i + 4 <= _hs_len && memcmp(_hs + i, "\r\n\r\n", 4)) i++;
  if (i + 4 > _hs_len) return n;
  _hs_len = i + 4;
  _hs[_hs_len] = 0;

  char const *key = hs_header("sec-websocket-key:");
  // (a key cut short must not be completed by what an earlier request left behind)
  if (!key || key + 28 > _hs + _hs_len || key[24] != '\r' || !origin_allowed(hs_header("origin:"))) {
    static char const deny[] = "HTTP/1.1 403 Forbidden\r\n\r\n";
    tx_send(NULL, 0, (uint8_t const *) deny, sizeof(deny) - 1);
    hang_up();
    return 0;
  }

  char accept[29];
  ws_accept(key, accept);
  strcpy(_hs, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ");
  strcat(_hs, accept);
  strcat(_hs, "\r\n\r\n");
  tx_send(NULL, 0, (uint8_t const *) _hs, strlen(_hs));
  _conn = CONN_WS;
  memset(&_ws, 0, sizeof(_ws));
  return n;
}

// Unwrap client frames and feed their payload to SLIP. Returns the number of
// raw bytes consumed: if SLIP can't take a payload byte, the rest stays in the
// chip until the next poll (same backpressure as the plain TCP path). After a
// hang-up the decoder is not entered again (its state is no longer valid).
static uint16_t ws_receive(uint8_t const *buf, uint16_t n) {
  for (uint16_t i = 0; i < n; i++) {
    uint8_t const b = buf[i];
    switch (_ws.state) {
      case 0:
        _ws.opcode = b & 0x0F;
        _ws.state = 1;
        break;

      case 1:
        // Client frames must be masked; no 64-bit lengths (DFU frames are small)
        if (!(b & 0x80) || (b & 0x7F) == 127) { hang_up(); return 0; }
        _ws.len = b & 0x7F;
        _ws.got = 0;
        _ws.mask_len = 0;
        _ws.state = (_ws.len == 126) ? 2 : 4;
        break;

      case 2: _ws.len = (uint16_t) b << 8; _ws.state = 3; break;
      case 3: _ws.len |= b; _ws.state = 4; break;

      case 4:
        _ws.mask[_ws.mask_len++] = b;
        if (_ws.mask_len < 4) break;
        if (_ws.opcode == 0x8) { hang_up(); return 0; }  // close
        _ws.state = _ws.len ? 5 : 0;
        break;

      default: {
        uint8_t const c = b ^ _ws.mask[_ws.got & 3];
        // Data frames (continuation, text, binary) carry the SLIP stream;
        // control frames (ping/pong) are skipped.
        if (_ws.opcode <= 0x2 && !hci_slip_rx_feed(&c, 1)) return i;
        if (++_ws.got == _ws.len) _ws.state = 0;
        break;
      }
    }
  }
  return n;
}
#endif // ETHERNET_DFU_NO_WEBSOCKET

static void rx_poll(void) {
  uint16_t avail = w_read16_stable(Sn_RX_RSR);
  if (!avail) return;

  uint8_t buf[64];
  uint16_t rd = w_read16(Sn_RX_RD);
  uint16_t n = avail < sizeof(buf) ? avail : sizeof(buf);
  for (uint16_t i = 0; i < n; i++) buf[i] = w_read(RX_BASE + ((rd + i) & BUF_MASK));

  // adafruit-nrfutil always starts with a SLIP frame delimiter, a browser
  // with "GET" (WebSocket upgrade). Anything else is not a DFU client: hang up.
  if (_conn == CONN_NEW) {
    if (buf[0] == SLIP_END) {
      _conn = CONN_SLIP;
#ifndef ETHERNET_DFU_NO_WEBSOCKET
    } else if (buf[0] == 'G') {
      _conn = CONN_WS_HANDSHAKE;
      _hs_len = 0;
#endif
    } else {
      _conn = CONN_CLOSING;
    }
  }

  // Not a DFU client, or already hung up on but the chip has not closed yet:
  // leave its data unread and ask again
  if (_conn == CONN_CLOSING) {
    hang_up();
    return;
  }

  // Same as the USB transport: when the DFU packet buffers are full, SLIP
  // discards up to the next frame (the host then times out waiting for the
  // ack; the upload has to be run again).
#ifndef ETHERNET_DFU_NO_WEBSOCKET
  uint16_t used = (_conn == CONN_SLIP) ? hci_slip_rx_feed(buf, n)
                : (_conn == CONN_WS)   ? ws_receive(buf, n)
                                       : ws_handshake(buf, n);
#else
  uint16_t used = hci_slip_rx_feed(buf, n);
#endif
  if (used) {
    _last_rx_ms = board_millis();
    w_write16(Sn_RX_RD, rd + used);
    if (!sock_cmd(CR_RECV)) chip_failed();
  }
}

void eth_dfu_task(void) {
  if (!_active) return;

  uint8_t const sr = w_read(Sn_SR);
  // An update is under way once the DFU transport has accepted a packet. From
  // then on a lost host means reset: the app area is erased, so the bootloader
  // comes back into Ethernet DFU with the transport in a clean state.
  bool const in_progress = dfu_startup_packet_received;

  if (sr == SR_ESTABLISHED) {
    rx_poll();
    tx_flush();
    _stable_ms = board_millis();
    uint32_t const idle = _stable_ms - _last_rx_ms;
    if (in_progress) {
      if (idle > IDLE_RESET_MS) NVIC_SystemReset();
    } else if (idle > CONNECT_IDLE_MS) {
      // Connected but silent: make room for another client. No reset, and the
      // DFU startup timer keeps running. (Asked again if the chip stays connected.)
      _last_rx_ms = _stable_ms;
      hang_up();
    }
    return;
  }

  if (sr == SR_LISTEN) {
    _stable_ms = _last_rx_ms = board_millis();  // the idle time of a connection counts from here
    return;
  }

  if (sr == SR_CLOSE_WAIT) {
    rx_poll();  // drain what the host sent before closing
    if (w_read(Sn_SR) == SR_CLOSE_WAIT && !w_read16_stable(Sn_RX_RSR) && !sock_cmd(CR_DISCON)) chip_failed();
  }

  // Closing, closed or in a transient state
  uint32_t const elapsed = board_millis() - _stable_ms;

  if (in_progress) {
    // Wait briefly for the update to complete, then reset for a clean retry
    if (elapsed > DISCONNECT_RESET_MS) NVIC_SystemReset();
    return;
  }

  if (sr == SR_INIT) {
    if (!sock_cmd(CR_LISTEN)) chip_failed();  // OPEN had not completed in sock_listen()
  } else if (sr == SR_CLOSED || elapsed > TRANSIENT_MS) {
    if (!sock_listen()) chip_failed();
  }
}

#endif // ETHERNET_DFU
