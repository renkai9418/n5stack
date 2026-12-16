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
import usb_bridge


class USBBridgeTest(unittest.TestCase):
    session = "a" * 32

    def test_workbench_session_state_and_reason(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(return_value={"sessions": [
            dict(id=self.session, title="Title", project="QA", agent="codex", state="idle")]})
        result = workstation.handle({"action": "list"})
        workstation.call.assert_called_once_with("?view=workbench")
        row, = usb_bridge.board_records(result)
        self.assertEqual((row["agent"], row["state"]), ("codex", "idle"))
        row, = usb_bridge.board_records({"turn": {"state": "busy", "reason": "other client"}})
        self.assertEqual(row["reason"], "other client")

    def test_message_line_budget(self):
        for text in ("中" * 640, "🙂" * 800, '\n"\\' * 400, "\x01" * 500, "a" * 641):
            with self.subTest(prefix=text[:1]):
                row = usb_bridge.message_record({"role": "assistant", "text": text})
                frame = usb_bridge.encode_frame(0xFFFFFFFF, "data", data=row)
                self.assertLessEqual(len(frame), 2048)
                self.assertEqual(json.loads(frame[len(usb_bridge.PREFIX):])["data"], row)
                self.assertTrue(text.startswith(row["text"]))
                self.assertGreater(len(row["text"]), 180)
                self.assertLessEqual(len(row["text"]), 640)
                self.assertEqual(row["truncated"], row["text"] != text)
        self.assertTrue(usb_bridge.message_record({"role": "user", "text": "abc", "truncated": True})["truncated"])

    def test_delivery_recovery_does_not_repeat_send(self):
        workstation = usb_bridge.Workstation(1, "test")
        frame = dict(action="send", session=self.session, text="QA")

        def call(path, body=None):
            if path.endswith("/history"):
                return {"fence": 7}
            if path.endswith("/send"):
                raise TimeoutError()
            self.assertTrue(path.endswith("/receipt?requestId=" + workstation.last_send[self.session]))
            return dict(recorded=True, requestId=workstation.last_send[self.session], state="accepted")

        workstation.call = Mock(side_effect=call)
        with patch("builtins.print"):
            self.assertEqual(workstation.handle(frame)["state"], "accepted")
        self.assertEqual(workstation.call.call_count, 3)
        for reply in (dict(recorded=True, requestId="wrong", state="accepted"), dict(recorded=False, state="unknown")):
            workstation.call = Mock(side_effect=[{"fence": 7}, TimeoutError(), reply])
            with patch("builtins.print"), self.assertRaisesRegex(RuntimeError, "send-unconfirmed"):
                workstation.handle(frame)
            self.assertEqual(workstation.call.call_count, 3)

    def test_preflight_timeout_never_posts_or_queries_receipt(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(side_effect=TimeoutError())
        with self.assertRaisesRegex(RuntimeError, "send-rejected"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        workstation.call.assert_called_once_with(f"/{self.session}/history")
        self.assertNotIn(self.session, workstation.last_send)

    def test_wrong_send_response_does_not_confirm_delivery(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(side_effect=[{"fence": 7}, {"requestId": "wrong", "state": "accepted"}])
        with patch("builtins.print"), self.assertRaisesRegex(RuntimeError, "send-unconfirmed"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        self.assertEqual(workstation.call.call_count, 2)

    def test_busy_history_never_posts(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(return_value={"fence": None, "turn": {"state": "busy"}})
        with self.assertRaisesRegex(RuntimeError, "busy"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        workstation.call.assert_called_once_with(f"/{self.session}/history")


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
