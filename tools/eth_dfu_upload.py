#!/usr/bin/env python3
"""
Upload application firmware to a device in Ethernet DFU mode
(wiscore_rak4631_ethernet_board bootloader), using the standard
adafruit-nrfutil serial DFU uploader over a TCP connection.

Works on Windows, macOS and Linux. Needs Python 3 and adafruit-nrfutil:

    python3 -m venv .venv
    . .venv/bin/activate            (Windows: .venv\\Scripts\\activate)
    pip install adafruit-nrfutil

Usage:

    python tools/eth_dfu_upload.py <device-ip>[:port] firmware.zip

Put the device in Ethernet DFU mode first (MeshCore: the `eth.ota` command, or
the config tool). The default port is 8024. Only application packages are
accepted. See docs/ethernet-dfu.md.
"""
import argparse
import sys

DEFAULT_PORT = 8024


def main():
    ap = argparse.ArgumentParser(description="Upload firmware over Ethernet DFU (adafruit-nrfutil over TCP).")
    ap.add_argument("device", help="device IP or hostname, optionally with :port (default %d)" % DEFAULT_PORT)
    ap.add_argument("package", help="DFU package (.zip), e.g. MeshCore's firmware.zip")
    args = ap.parse_args()

    host, _, port = args.device.rpartition(":") if ":" in args.device else (args.device, "", "")
    if port and not (port.isdigit() and 0 < int(port) < 65536):
        ap.error("invalid port in %r (use <device-ip>[:port]; the device is IPv4 only)" % args.device)
    port = int(port) if port else DEFAULT_PORT
    url = "socket://%s:%d" % (host or args.device, port)

    try:
        import serial
        import nordicsemi.dfu.dfu_transport_serial as transport
        from nordicsemi.__main__ import cli
    except ImportError:
        sys.exit("adafruit-nrfutil is not installed in this Python environment.\n"
                 "Install it with:  pip install adafruit-nrfutil")

    # adafruit-nrfutil only opens serial ports; pyserial can open a TCP socket
    # through the same interface (socket://host:port). Without real serial
    # lines there is nothing to toggle (DTR/RTS), so skip those options.
    transport.Serial = lambda port, *a, timeout=1.0, **kw: serial.serial_for_url(port, timeout=timeout)

    # adafruit-nrfutil exits with status 0 even when the upload fails: watch
    # its output for the success line instead.
    class Tee:
        def __init__(self, out):
            self.out, self.seen = out, ""
        def write(self, s):
            self.seen = (self.seen + s)[-4096:]
            return self.out.write(s)
        def flush(self):
            self.out.flush()
    tee = Tee(sys.stdout)
    sys.stdout = tee

    try:
        cli.main(["dfu", "serial", "--singlebank", "-p", url, "-pkg", args.package], standalone_mode=False)
    except SystemExit:
        pass
    except Exception as e:  # connection refused, timeouts, ...
        print("Error: %s" % e)
    finally:
        sys.stdout = tee.out

    if "Device programmed." in tee.seen:
        return 0
    print("\nUpload FAILED. If the device was already being updated it stays in Ethernet DFU mode:"
          " check the connection and run this again.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
