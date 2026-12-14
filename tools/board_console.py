"""Open an ESP32-S3 console without an intentional reset."""
import os
import sys

import serial
from serial.tools import list_ports


def native_usb_on_mac(device):
    if sys.platform != "darwin":
        return False
    # macOS exposes both the call-in and call-out names for the same port.
    name = os.path.realpath(device).replace("/dev/tty.", "/dev/cu.")
    return any(info.device.replace("/dev/tty.", "/dev/cu.") == name
               and (info.vid, info.pid) == (0x303A, 0x1001) for info in list_ports.comports())


def open_console(device, *, timeout):
    port = serial.Serial(port=None, baudrate=115200, timeout=timeout, write_timeout=3)
    port.port = device
    # On the Mac native USB Serial/JTAG port, lowering both signals on open
    # can reset the board. Keep the old levels on USB-to-UART adapters.
    port.dtr = port.rts = native_usb_on_mac(device)
    port.open()
    return port
