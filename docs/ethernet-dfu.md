# Firmware update over Ethernet (RAK4631 + RAK13800)

The `wiscore_rak4631_ethernet_board` bootloader adds a firmware update mode over a RAK13800 (W5100S) Ethernet module. It is installed the same way as `wiscore_rak4631_board` (UF2), and is otherwise the same bootloader.

On a board without a RAK13800 the only difference is that the WisBlock slot power (3V3_S, switched by WB_IO2) stays on while the bootloader runs, and is still on when the application starts.

**Tested only on a RAK4631 + RAK13800 + RAK19018 (PoE) on a RAK19007 base board.** Other base boards, slots and Ethernet modules are untested.

## How the application starts it

The bootloader embeds the string `OTAFIX-ETHDFU-1` right after its vector table, so the application can check that Ethernet DFU is available before asking for it. To start an update, the application:

1. writes its network config to no-init RAM at `0x20007FC0` (28 bytes: magic, IP, netmask, gateway, MAC, TCP port, checksum; see `src/eth_dfu.h`),
2. sets `GPREGRET` to `0x45`,
3. resets.

In MeshCore Ethernet builds this is the `eth.ota` command. The bootloader then listens on that TCP port (8024 in MeshCore) and speaks the same protocol as USB serial DFU, either directly over TCP or inside a WebSocket. The first byte of a connection tells them apart.

## Uploading

- **From a browser:** the MeshCore config tool, served from `localhost`, uploads the firmware over a WebSocket. Browser pages are only accepted from `localhost` / `127.0.0.1` (http or https, any port), so another web site can't push firmware to the device. A page served over https usually can't open the plain `ws://` connection to the device at all: use http.
- **From the command line:** `tools/eth_dfu_upload.py` runs the standard `adafruit-nrfutil` uploader over TCP, on Windows, macOS and Linux:

  ```
  python3 -m venv .venv
  . .venv/bin/activate            # Windows: .venv\Scripts\activate
  pip install adafruit-nrfutil
  python tools/eth_dfu_upload.py <device-ip> firmware.zip
  ```

  It exits with status 0 only when the device reports `Device programmed.` (`adafruit-nrfutil` itself exits with 0 even when an upload fails).

A TCP-backed pseudo serial port (`socat pty,link=/tmp/ttyETH,raw tcp:<device-ip>:8024`) does not work with an unmodified `adafruit-nrfutil` on Linux: it toggles DTR when it opens the port, which a pty refuses. Use `tools/eth_dfu_upload.py` instead.

## Behaviour

- **Application images only.** A SoftDevice or bootloader package is refused before anything is erased: the connection is closed and the device restarts its firmware. Update those over USB/UF2.
- **Nothing uploaded:** if no update starts within 5 minutes, the bootloader starts the existing firmware again. A client that connects and sends nothing is disconnected after 30 seconds, so it can't keep the single connection busy.
- **Connection lost mid-update:** if the connection drops, or the host goes silent for a minute, the bootloader resets and comes back in Ethernet update mode with the same network config. Run the upload again. It stays in Ethernet update mode for as long as there is no valid firmware.
- **Power lost mid-update:** just before erasing the old firmware, the bootloader stores the network config in its settings page (flash). If power is lost from then on, the next power-on comes back in Ethernet update mode with the same IP address and MAC. The copy is removed when a new firmware has been installed, by any method. There is a window of about 0.1 s, while the settings page itself is being rewritten, where a power loss leaves the device in BLE OTA mode instead.
- **Ethernet module not answering:** the bootloader resets the W5100S, then switches the slot power off and on up to 3 times. If the module still doesn't answer, it starts the firmware, or BLE OTA if there is none. With no firmware, every later boot tries Ethernet again first (about 2.5 s).
- **Double reset** still enters UF2 mode, in all of these states.

## Power over Ethernet and batteries

The RAK19018 PoE module (Ag9905MT) specifies a minimum load of 200 mA at 5 V. This node draws roughly half of that with the Ethernet link up, and less with it down. Below the minimum load, a PoE switch may remove power. The bootloader keeps the slot powered and avoids resetting the W5100S, to keep the load as high as it can be, but that does not guarantee PoE-only operation, **which is untested**.

A battery is recommended for all PoE nodes, not only during updates. A charged LiPo keeps the node in update mode through a pulled cable or a PoE drop for a few hours (it draws about 100–140 mA): finish the retry within that time. If the battery runs out as well, the node still comes back in Ethernet update mode when power returns, as described above.

## Known limitations

- **No authentication, no signature check:** anyone on the network can connect to the update port while it is open (up to 5 minutes, or for as long as there is no valid firmware) and install any application firmware. A connection that starts with neither a SLIP frame nor a WebSocket upgrade request is dropped, and a WebSocket from a browser is only accepted when the page was served from `localhost`. That stops other web sites and most scanners, but not a deliberate attacker on the network, nor a page or program running on a computer that can reach the device. Only use it on a trusted network.
- **Power-loss recovery is untested on hardware.** It has only run in a host simulation of the bootloader code.
- **IP address:** the bootloader keeps the IP the application had, as a static address, with no DHCP renewal. On networks with very short leases the address could be handed to another device meanwhile. Reserve the address in the DHCP server.
- **Slow flash erase:** `adafruit-nrfutil` assumes a fixed erase time per page. If the erase takes over about a second longer than that, the upload aborts; the bootloader resets and you can retry. This is the same over USB.
- **`adafruit-nrfutil` exit status** is 0 even when the upload fails: check for `Device programmed.` in its output.

## Flash size

The bootloader region is 38,912 bytes. With WebSocket support, this board's bootloader leaves about 470 bytes free when built with GCC 14.2 (Debian), and about 1.2 KB with Arm GNU Toolchain 12.3.Rel1.

If it ever stops fitting, `make BOARD=wiscore_rak4631_ethernet_board ETHERNET_DFU_WEBSOCKET=0 all` leaves the WebSocket support out, which saves about 1.5 KB. Uploads then only work with the command-line tool. The other boards are not affected: they don't build any of this code.
