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
import provision_studio
import provision_wifi
import usb_bridge
import usb_note_qa


class USBNoteTest(unittest.TestCase):
    def test_one_local_note_and_resume(self):
        frames = [dict(type="qa-note-opus", job=7, index=i, samples=4640, frames=5, data="YQ==")
                  for i in range(5)]
        for resume, samples in ((False, 4640), (True, 4640), (False, 4639)):
            with self.subTest(resume=resume, samples=samples), \
                    patch.object(usb_note_qa, "open_console") as port, \
                    patch.object(usb_note_qa, "read_frame") as read, \
                    patch.object(usb_note_qa, "local_request") as request:
                start = [] if resume else [dict(status="qa-note-ready")]
                read.side_effect = [dict(status="pong"), *start, frames[0], frames[0],
                                    *frames[1:], dict(status="note-complete")]
                request.side_effect = [dict(ready=True), dict(audioSamples=samples, transcript="好。",
                                       speechResult="text", inferenceMs=3, decodeMs=1)]
                if samples == 4640:
                    self.assertTrue(usb_note_qa.transcribe("fake", 16884, resume))
                else:
                    with self.assertRaises(ValueError):
                        usb_note_qa.transcribe("fake", 16884, resume)
                self.assertEqual(request.call_args.args, (16884, "/transcribe",
                                 b"\x00\x01a" * 5 + b"\x00\x00\x00\x00\x12\x20"))
                commands = [call.args[0] for call in port.return_value.__enter__.return_value.write.call_args_list]
                self.assertEqual(b"qa-note-arm\n" in commands, not resume)
                replies = [json.loads(c.split(b" ", 1)[1]) for c in commands if c.startswith(b"qa-note-reply ")]
                self.assertEqual([r["job"] for r in replies], [7] if samples == 4640 else [])
                if not resume:
                    self.assertEqual(commands[-1], b"qa-note-off\n")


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

    def test_usb_snapshot_metadata_and_exact_target(self):
        info = dict(phase="external-running", refreshPending=True, retryAfterMs=2000, stale=True, revision=6)
        a, s = usb_bridge.board_records({"agents": [dict(id="codex", name="Codex", quota={"windows": []}, **info)],
            "sessions": [dict(id=self.session, title="Title", project="QA", state="busy", **info)]})
        self.assertTrue(a["stale"])
        self.assertEqual((s["phase"], s["retryAfterMs"], s["revision"]), ("external-running", 2000, 6))
        row, = usb_bridge.board_records({"turn": dict(state="waiting-for-input", phase="confirming",
            turnId="x" * 512, reason="中" * 1000, refreshPending=True)})
        self.assertEqual((row["turnId"], row["phase"]), ("x" * 512, "confirming"))
        self.assertLessEqual(len(usb_bridge.encode_frame(0xFFFFFFFF, "data", data=row)), 2048)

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
            if path.endswith("/history?compact=1"):
                return {"fence": 7, "session": {"id": self.session}, "turn": {"state": "idle"}}
            if path.endswith("/send"):
                raise TimeoutError()
            self.assertTrue(path.endswith("/receipt?requestId=" + workstation.last_send[self.session]))
            return dict(recorded=True, requestId=workstation.last_send[self.session], state="accepted")

        workstation.call = Mock(side_effect=call)
        with patch("builtins.print"):
            self.assertEqual(workstation.handle(frame)["state"], "accepted")
        self.assertEqual(workstation.call.call_count, 3)
        for reply in (dict(recorded=True, requestId="wrong", state="accepted"), dict(recorded=False, state="unknown")):
            workstation.call = Mock(side_effect=[{"fence": 7, "session": {"id": self.session}, "turn": {"state": "idle"}}, TimeoutError(), reply])
            with patch("builtins.print"), self.assertRaisesRegex(RuntimeError, "send-unconfirmed"):
                workstation.handle(frame)
            self.assertEqual(workstation.call.call_count, 3)

    def test_preflight_timeout_never_posts_or_queries_receipt(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(side_effect=TimeoutError())
        with self.assertRaisesRegex(RuntimeError, "send-rejected"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        workstation.call.assert_called_once_with(f"/{self.session}/history?compact=1")
        self.assertNotIn(self.session, workstation.last_send)

    def test_wrong_send_response_does_not_confirm_delivery(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(side_effect=[{"fence": 7, "session": {"id": self.session}, "turn": {"state": "idle"}}, {"requestId": "wrong", "state": "accepted"}])
        with patch("builtins.print"), self.assertRaisesRegex(RuntimeError, "send-unconfirmed"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        self.assertEqual(workstation.call.call_count, 2)

    def test_lookup_failure_does_not_reject_the_send(self):
        for failure in (TimeoutError(), RuntimeError("busy"), RuntimeError("session-unavailable")):
            with self.subTest(error=str(failure)), patch("builtins.print"):
                w = usb_bridge.Workstation(1, "test")
                w.call = Mock(side_effect=[{"fence": 7, "session": {"id": self.session}, "turn": {"state": "idle"}}, TimeoutError(), failure])
                port, stopped = Mock(), Mock()
                stopped.is_set.side_effect = [False, False, True]
                port.read_until.side_effect = [
                    usb_bridge.encode_frame(4, "request", action="send", session=self.session, text="QA"),
                    usb_bridge.encode_frame(4, "device-data")]
                frames = []
                usb_bridge.service_board(port, frames.append, w, stopped)
                data, reply = (json.loads(f[len(usb_bridge.PREFIX):]) for f in frames)
                self.assertEqual(data["data"], dict(kind="receipt", state="unknown", recorded=False,
                                                    requestId=w.last_send[self.session]))
                self.assertEqual(reply["type"], "reply")
                self.assertEqual(w.call.call_count, 3)
                self.assertTrue(w.call.call_args.args[0].endswith("/receipt?requestId=" + w.last_send[self.session]))

    def test_usb_stop_requires_same_turn(self):
        current = {"state": "running", "turnId": "A"}
        history = {"fence": 7, "turn": current}
        for action in ("cancel-turn", "cancel"):
            for turn in ({"state": "running", "turnId": "B"}, {"state": "cancelling", "turnId": "A"},
                         {"state": "completed", "turnId": "A"}, {"state": "running"}, None):
                with self.subTest(action=action, turn=turn):
                    w = usb_bridge.Workstation(1, "test")
                    w.call = Mock(side_effect=[history, {"turn": turn, "fence": 7}])
                    row, = usb_bridge.board_records(w.handle(dict(session=self.session, action="history")))
                    self.assertEqual(row["turnId"], "A")
                    frame = dict(action=action, session=self.session)
                    if action == "cancel-turn":
                        frame["text"] = row["turnId"]
                    with self.assertRaisesRegex(RuntimeError, "turn-changed|no-active-turn"):
                        w.handle(frame)
                    self.assertEqual(w.call.call_count, 2)
                    for call in w.call.call_args_list:
                        self.assertEqual(call.args, (f"/{self.session}/history",))

    def test_usb_stop_once_and_timeout(self):
        history = {"fence": 8, "turn": {"state": "running", "turnId": "A"}}
        frame = dict(action="cancel-turn", session=self.session, text="A")
        w = usb_bridge.Workstation(1, "test")
        w.call = Mock(side_effect=[history, history, {"state": "cancelling"}, history, history])
        w.handle(dict(action="history", session=self.session))
        self.assertEqual(w.handle(frame)["state"], "cancelling")
        self.assertEqual(w.call.call_args.args[1]["turnId"], "A")
        with self.assertRaisesRegex(RuntimeError, "turn-changed"):
            w.handle(frame)
        self.assertEqual(w.call.call_count, 3)
        w.handle(dict(action="history", session=self.session))
        with patch("usb_bridge.time.monotonic", side_effect=[0, 15]), self.assertRaisesRegex(RuntimeError, "turn-changed"):
            w.handle(frame)
        self.assertEqual(w.call.call_count, 5)

    def test_usb_revoked_and_unreachable_are_distinct(self):
        for status, error, reason in ((401, "unauthorized", "workstation-unpaired"), (503, "busy", "busy"),
                                      (404, "session-unavailable", "session-unavailable")):
            with self.subTest(status=status), patch("usb_bridge.http.client.HTTPConnection") as connection:
                response = connection.return_value.getresponse.return_value
                response.status = status
                response.read.return_value = json.dumps({"error": error}).encode()
                w = usb_bridge.Workstation(1, "test")
                with self.assertRaisesRegex(RuntimeError, reason):
                    w.handle(dict(action="send", session=self.session, text="test"))
                self.assertEqual(connection.return_value.request.call_count, 1)

    def test_send_requires_current_idle_session(self):
        for state in ("busy", "running", "waiting-on-workstation", "cancelling", "waiting-for-input",
                      "read-only", "unknown", None):
            with self.subTest(state=state), patch("builtins.print"):
                w = usb_bridge.Workstation(1, "test")
                w.call = Mock(return_value={"session": {"id": self.session}, "fence": 7, "turn": {"state": state}})
                with self.assertRaises(RuntimeError):
                    w.handle(dict(action="send", session=self.session, text="QA"))
                w.call.assert_called_once_with(f"/{self.session}/history?compact=1")
                self.assertNotIn(self.session, w.last_send)

    def test_send_rechecks_fence_session_and_deadline(self):
        current = {"session": {"id": self.session}, "fence": 7, "turn": {"state": "idle"}}
        for reply, delay in ((dict(current, fence=8), 0), (dict(current, session={"id": "b" * 32}), 0),
                             (dict(current, session=None), 0), (current, 15)):
            with self.subTest(reply=reply, delay=delay):
                w = usb_bridge.Workstation(1, "test")
                w.call = Mock(side_effect=[current, reply])
                w.handle(dict(action="history", session=self.session))
                with patch("usb_bridge.time.monotonic", side_effect=[0, delay]), self.assertRaises(RuntimeError):
                    w.handle(dict(action="send", session=self.session, text="QA"))
                self.assertEqual(w.call.call_count, 2)
                self.assertNotIn(self.session, w.last_send)

    def test_busy_history_never_posts(self):
        workstation = usb_bridge.Workstation(1, "test")
        workstation.call = Mock(return_value={"fence": None, "turn": {"state": "busy"}})
        with self.assertRaisesRegex(RuntimeError, "busy"):
            workstation.handle(dict(action="send", session=self.session, text="QA"))
        workstation.call.assert_called_once_with(f"/{self.session}/history?compact=1")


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

    def test_provisioning_preserves_unsaved_text(self):
        detail = "unsaved-text"
        with patch.object(provision_wifi, "open_console") as console, patch.object(Path, "read_text", return_value="test"):
            port = console.return_value.__enter__.return_value
            port.readline.side_effect = [b'@mageai {"wifiConfigured":true}\n',
                                         b'@mageai {"status":"wifi-error","detail":"unsaved-text"}\n']
            config = {"lan": {"certFile": "test", "address": "192.0.2.1", "port": 1}, "token": "test"}
            with self.assertRaisesRegex(RuntimeError, "草稿"):
                provision_wifi.provision("fake", config, "test", "test")
            self.assertEqual(port.write.call_count, 2)
        with patch.object(provision_studio, "read_frame", return_value={"status": "studio-config-error", "detail": detail}):
            with self.assertRaisesRegex(RuntimeError, "draft"):
                provision_studio.configure(Mock(), "test")
        with patch.object(provision_relay, "open_console"), patch.object(sys, "argv", ["relay", "fake", "--clear"]), \
                patch.object(provision_relay, "read_frame", side_effect=[{"relayConfigured": True},
                                                                        {"status": "busy", "detail": detail}]):
            with self.assertRaisesRegex(RuntimeError, "draft"):
                provision_relay.main()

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
