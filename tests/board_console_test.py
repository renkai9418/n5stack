"""Console tests use a fake port. Never enumerate or open a real serial device."""
import json
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import board_console
import provision_relay


class ConsoleTest(unittest.TestCase):
    def test_signal_levels_before_open(self):
        for platform, device, vid, pid, level in (
            ("darwin", "/dev/cu.usbmodem1", 0x303A, 0x1001, True),
            ("darwin", "/dev/tty.usbmodem1", 0x303A, 0x1001, True),
            ("darwin", "/dev/cu.usbmodem2", 0x303A, 0x1001, False),
            ("darwin", "/dev/cu.usbmodem1", 0x10C4, 0xEA60, False),
            ("linux", "/dev/cu.usbmodem1", 0x303A, 0x1001, False),
        ):
            port = Mock()
            observed = []
            port.open.side_effect = lambda: observed.append((port.port, port.dtr, port.rts))
            info = SimpleNamespace(device="/dev/cu.usbmodem1", vid=vid, pid=pid)
            with self.subTest(device=device, platform=platform, pid=pid), \
                    patch.object(sys, "platform", platform), \
                    patch.object(board_console.list_ports, "comports", return_value=[info]), \
                    patch.object(board_console.serial, "Serial", return_value=port):
                self.assertIs(board_console.open_console(device, timeout=0.15), port)
                self.assertEqual(observed, [(device, level, level)])

    def test_voice_token_in_frame(self):
        profile = dict.fromkeys(("directorUrl", "relayHostId", "desktopPublicKeyB64",
                                 "resumeToken", "deviceToken"), "test")
        for token in ("a1" * 32, "b2" * 32, None):
            values = {**profile, "ignored": "extra"}
            if token is not None:
                values["voiceToken"] = token
            port = Mock()
            provision_relay.send(port, {"type": "relay-config", **provision_relay.relay_profile(values)})
            frame = json.loads(port.write.call_args.args[0].split(b" ", 1)[1])
            self.assertNotIn("ignored", frame)
            self.assertEqual(frame.get("voiceToken"), token)
            self.assertEqual("voiceToken" in frame, token is not None)
        for invalid in ("", "a" * 63, "F" * 64, "x" * 64, 123, None):
            with self.assertRaises(ValueError):
                provision_relay.relay_profile({**profile, "voiceToken": invalid})


if __name__ == "__main__":
    unittest.main()
