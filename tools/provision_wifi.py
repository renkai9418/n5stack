#!/usr/bin/env python3
"""One-time ESP32-S3 Wi-Fi setup over USB, with a form served only on this Mac."""
import argparse
import html
import json
import secrets
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import parse_qs

from board_console import open_console

PREFIX = b"@mageai "


def provision(serial_port, config, ssid, password):
    lan = config["lan"]
    certificate = Path(lan["certFile"]).read_text(encoding="ascii")
    payload = {
        "type": "wifi-config",
        "ssid": ssid,
        "password": password,
        "address": lan["address"],
        "port": lan["port"],
        "token": config["token"],
        "certificate": certificate,
    }
    frame = PREFIX + json.dumps(payload, ensure_ascii=False).encode("utf-8") + b"\n"
    if len(frame) > 2048:
        raise ValueError("配置过长。")
    with open_console(serial_port, timeout=0.25) as port:
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            port.write(b"info\n")
            line = port.readline()
            if line.startswith(PREFIX):
                try:
                    if "wifiConfigured" in json.loads(line[len(PREFIX):]):
                        break
                except ValueError:
                    pass
        else:
            raise RuntimeError("开发板没有回应。请确认已烧录 Wi-Fi 版固件，并关闭占用串口的程序。")
        port.write(frame)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            line = port.readline()
            if not line.startswith(PREFIX):
                continue
            try:
                response = json.loads(line[len(PREFIX):])
            except ValueError:
                continue
            if response.get("status") == "wifi-configured":
                return
            if response.get("status") == "wifi-error":
                if response.get("detail") == "unsaved-text":
                    raise RuntimeError("请先在设备上处理草稿和速记，再重新配网。")
                raise RuntimeError("开发板未接受配网配置。请检查 Wi-Fi 名称和密码格式。")
    raise RuntimeError("开发板没有确认写入。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial_port")
    parser.add_argument("workstation_config", type=Path)
    parser.add_argument("--ssid", default="")
    parser.add_argument("--hotspot", action="store_true", help="show phone hotspot instructions")
    args = parser.parse_args()
    config = json.loads(args.workstation_config.read_text())
    if "lan" not in config:
        parser.error("workstation configuration has no LAN HTTPS settings")
    route = "/" + secrets.token_urlsafe(24)

    def form(error=""):
        note = f"<p role='alert'>{html.escape(error)}</p>" if error else ""
        guidance = (
            "请保持手机热点开启，在这里输入热点名称和密码。iPhone 请开启「最大兼容性」。"
            if args.hotspot else "用与 Mac 相同的 2.4 GHz Wi-Fi。USB 只用于这次写入。"
        )
        return f"""<h1>声递配网</h1><p>{guidance}</p>
        {note}<form method="post" autocomplete="off">
        <label>Wi-Fi 名称（SSID）<input name="ssid" required maxlength="32" value="{html.escape(args.ssid, quote=True)}"></label>
        <label>Wi-Fi 密码<input name="password" type="password" maxlength="63"></label>
        <button type="submit">写入开发板</button></form>"""

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def allowed(self):
            return self.path == route and self.headers.get("Host") == f"127.0.0.1:{self.server.server_port}"

        def page(self, content, code=200):
            document = f"""<!doctype html><html lang="zh-CN"><meta charset="utf-8">
            <meta name="viewport" content="width=device-width,initial-scale=1"><title>声递配网</title>
            <style>body{{max-width:32rem;margin:4rem auto;padding:1rem;font:17px system-ui;color:#182334}}
            label{{display:block;margin:1rem 0}}input{{display:block;font:inherit;width:100%;padding:.45rem;box-sizing:border-box}}
            button{{font:inherit;padding:.55rem .9rem}}</style><main>{content}</main></html>"""
            self.send_response(code)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'")
            self.end_headers()
            self.wfile.write(document.encode("utf-8"))

        def do_GET(self):
            if self.allowed():
                self.page(form())
            else:
                self.send_error(404)

        def do_POST(self):
            if not self.allowed():
                self.send_error(404)
                return
            length = self.headers.get("Content-Length", "")
            if not length.isdigit() or int(length) > 512:
                self.send_error(400)
                return
            try:
                data = parse_qs(self.rfile.read(int(length)).decode("utf-8"), keep_blank_values=True)
                ssid = data.get("ssid", [""])[0]
                password = data.get("password", [""])[0]
                if not 1 <= len(ssid.encode("utf-8")) <= 32:
                    raise ValueError("Wi-Fi 名称长度不正确。")
                if password and not 8 <= len(password.encode("utf-8")) <= 63:
                    raise ValueError("Wi-Fi 密码必须是 8 到 63 字节。")
                provision(args.serial_port, config, ssid, password)
            except (ValueError, OSError, RuntimeError) as error:
                message = str(error) if isinstance(error, (ValueError, RuntimeError)) else "无法打开串口。请确认开发板已接上并关闭其他串口程序。"
                self.page(form(message), 400)
                return
            self.server.finished = True
            self.page("<h1>已写入开发板</h1><p>开发板正在重启。屏幕显示 Wi-Fi ready 后，点 Sessions。</p>")

    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        server.timeout = 1
        server.finished = False
        print(f"http://127.0.0.1:{server.server_port}{route}", flush=True)
        deadline = time.monotonic() + 600
        while not server.finished and time.monotonic() < deadline:
            server.handle_request()


if __name__ == "__main__":
    main()
