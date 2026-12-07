#!/usr/bin/env python3
"""Checks printer_status, print_pause, print_resume and print_stop for printers no agent reports for, which they read
and command through the print host: a Flashforge printer over its local API and an Elegoo Centauri Carbon 2 over its
MQTT broker, each a stub inside the test process. Its design is the test_printer_job entry of
tools/mcp/test-entries/windows_web.md.

    tools/mcp/orca_mcp.py launch
    tools/mcp/test_printer_job.py

The Flashforge host reaches its local API on port 8898 of the printer's address and the CC2 host its broker on port 1883
after asking its serial number on UDP port 52700, so the stubs listen on 127.0.0.1 there; where a port is taken the test
prints SKIP and exits 0. On each printer: with no job the status reads idle and every job command is refused
printer_state, sending nothing; with a job printing the status reads its file, progress, layers, times, temperatures
and slot, and pause, then resume, then stop each reach the stub as the printer's own command, the job's state stepping
as the printer's would; a refused access code is auth_failed. The Flashforge without its serial number is refused
no_credentials and with the stub stopped unreachable. Last, a printer whose print host reports no job (OctoPrint) reads
as no printer connected, as before. Nothing is sent to a real printer. Exits 0 when every check passes.
"""

import errno
import http.server
import json
import os
import socket
import socketserver
import struct
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import orca_mcp  # noqa: E402
from checks import KLIPPER, Checks, dialogs, presets, run, start  # noqa: E402

AD5X, AD5X_STD, FF_PLA = "Flashforge AD5X 0.4 nozzle", "0.20mm Standard @FF AD5X", "Generic PLA @Flashforge"
CC2, CC2_STD, CC2_PLA = "Elegoo Centauri Carbon 2 0.4 nozzle", "0.20mm Standard @Elegoo CC2 0.4 nozzle", "Elegoo PLA @ECC2"
AD5X_MODEL = {"vendor": "Flashforge", "model": "Flashforge AD5X", "nozzles": ["0.4"]}
CC2_MODEL = {"vendor": "Elegoo", "model": "Elegoo Centauri Carbon 2", "nozzles": ["0.4"]}
# Values for the stubs only: no printer has them.
FF_SERIAL, FF_CODE = "SNMCPTEST0001", "mcp-test-code"
CC2_SERIAL, CC2_CODE = "CC2MCPTEST01", "mcp-cc2-code"
FF_PORT, MQTT_PORT, DISCOVERY_PORT = 8898, 1883, 52700


class StubFlashforge:
    """The Flashforge local API's POST /detail, answered with the stub's job when the serial number and check code are
    the test's (else a non-zero code, as a printer refusing them), and POST /control, whose jobCtl_cmd actions it
    keeps and applies to the job as the printer would."""

    def __init__(self):
        self.status, self.controls, self.refuse_code = "ready", [], False
        stub = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def reply(self, body):
                data = json.dumps(body).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                sent = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
                if stub.refuse_code or sent.get("serialNumber") != FF_SERIAL or sent.get("checkCode") != FF_CODE:
                    return self.reply({"code": 1, "message": "check code error"})
                if self.path == "/detail":
                    return self.reply({"code": 0, "message": "Success", "detail": stub.detail()})
                if self.path == "/control":
                    payload = sent.get("payload", {})
                    action = payload.get("args", {}).get("action")
                    stub.controls.append((payload.get("cmd"), action))
                    stub.status = {"pause": "paused", "continue": "printing", "cancel": "cancel"}.get(action, stub.status)
                    return self.reply({"code": 0, "message": "Success"})
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", FF_PORT), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def detail(self):
        busy = self.status not in ("ready",)
        return {"status": self.status, "printFileName": "cube.gcode" if busy else "", "printProgress": 0.5 if busy else 0.0,
                "printLayer": 20 if busy else 0, "targetPrintLayer": 40 if busy else 0, "printDuration": 600 if busy else 0,
                "estimatedTime": 610 if busy else 0, "rightTemp": 219.5, "rightTargetTemp": 220.0 if busy else 0.0,
                "platTemp": 60.0, "platTargetTemp": 60.0 if busy else 0.0, "chamberTemp": 0, "chamberTargetTemp": 0,
                "errorCode": "", "hasMatlStation": True,
                "matlStationInfo": {"currentSlot": 2, "slotCnt": 4, "slotInfos": []}}

    def stop(self):
        self.server.shutdown()
        self.server.server_close()


def mqtt_string(data, at):
    size = struct.unpack(">H", data[at:at + 2])[0]
    return data[at + 2:at + 2 + size].decode(), at + 2 + size


def mqtt_packet(kind, body):
    size, length = len(body), b""
    while True:
        byte, size = size % 128, size // 128
        length += bytes([byte | (0x80 if size else 0)])
        if not size:
            return bytes([kind]) + length + body


def mqtt_publish(topic, payload):
    name = topic.encode()
    return mqtt_packet(0x30, struct.pack(">H", len(name)) + name + json.dumps(payload).encode())


class StubCc2:
    """A Centauri Carbon 2's discovery on UDP 52700 and the part of its MQTT broker the host uses: CONNECT (refused
    with return code 5 for any password but the test's), SUBSCRIBE, the api_register registration, and on api_request
    the status (1002), the CANVAS (2005) and the job commands (1021 pause, 1023 resume, 1022 stop), which it keeps and
    applies to the job as the printer would."""

    def __init__(self):
        self.status, self.sub_status, self.methods = 1, 0, []
        stub = self
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", DISCOVERY_PORT))
        threading.Thread(target=self.discovery, daemon=True).start()

        class Broker(socketserver.BaseRequestHandler):
            def handle(self):
                stub.session(self.request)

        socketserver.ThreadingTCPServer.allow_reuse_address = True
        self.server = socketserver.ThreadingTCPServer(("127.0.0.1", MQTT_PORT), Broker)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def discovery(self):
        while True:
            try:
                data, sender = self.udp.recvfrom(2048)
            except OSError:
                return
            if json.loads(data or b"{}").get("method") == 7000:
                self.udp.sendto(json.dumps({"id": 0, "result": {"sn": CC2_SERIAL, "machine_model": "Centauri Carbon 2",
                                                                  "protocol_version": "1.0.0"}}).encode(), sender)

    def job(self):
        busy = self.status == 2
        return {"error_code": 0,
                "extruder": {"temperature": 218, "target": 220 if busy else 0},
                "heater_bed": {"temperature": 59, "target": 60 if busy else 0},
                "machine_status": {"status": self.status, "sub_status": self.sub_status, "progress": 37 if busy else 0,
                                   "exception_status": []},
                "print_status": {"filename": "cube.gcode" if busy else "", "current_layer": 9 if busy else 0,
                                 "print_duration": 300 if busy else 0, "remaining_time_sec": 520 if busy else 0}}

    def canvas(self):
        trays = [{"tray_id": i, "status": 2 if (self.status == 2 and i == 1) else 1, "brand": "Generic",
                  "filament_type": "PLA", "filament_name": "PLA", "filament_color": "#FFFFFF"} for i in range(4)]
        return {"error_code": 0, "canvas_info": {"active_canvas_id": 0, "active_tray_id": 1 if self.status == 2 else -1,
                                                 "canvas_list": [{"canvas_id": 0, "connected": 1, "tray_list": trays}]}}

    def answer(self, method, params):
        if method == 1002:
            return self.job()
        if method == 2005:
            return self.canvas()
        if method in (1021, 1022, 1023):
            self.methods.append(method)
            self.sub_status = {1021: 2502, 1023: 2075, 1022: 2504}[method]
            return {"error_code": 0}
        return {"error_code": 1}

    def session(self, conn):
        buffer, client = b"", None
        while True:
            try:
                data = conn.recv(4096)
            except OSError:
                return
            if not data:
                return
            buffer += data
            while len(buffer) >= 2:
                size, mult, at = 0, 1, 1
                while at < len(buffer):
                    byte = buffer[at]
                    size += (byte & 127) * mult
                    mult *= 128
                    at += 1
                    if not byte & 128:
                        break
                else:
                    break
                if len(buffer) < at + size:
                    break
                kind, body, buffer = buffer[0] >> 4, buffer[at:at + size], buffer[at + size:]
                if kind == 1:  # CONNECT: protocol name, level, flags, keep-alive, then client id, user, password
                    _, pos = mqtt_string(body, 0)
                    pos += 4
                    client, pos = mqtt_string(body, pos)
                    _user, pos = mqtt_string(body, pos)
                    password, pos = mqtt_string(body, pos)
                    conn.sendall(mqtt_packet(0x20, bytes([0, 0 if password == CC2_CODE else 5])))
                elif kind == 8:  # SUBSCRIBE
                    conn.sendall(mqtt_packet(0x90, body[:2] + b"\x00"))
                elif kind == 12:  # PINGREQ
                    conn.sendall(mqtt_packet(0xD0, b""))
                elif kind == 3:  # PUBLISH, QoS 0
                    topic, pos = mqtt_string(body, 0)
                    message = json.loads(body[pos:] or b"{}")
                    if topic == f"elegoo/{CC2_SERIAL}/api_register":
                        conn.sendall(mqtt_publish(f"elegoo/{CC2_SERIAL}/{message['request_id']}/register_response",
                                                  {"client_id": message["client_id"], "error": "ok"}))
                    elif topic.endswith("/api_request") and "method" in message:
                        reply = {"id": message["id"], "method": message["method"],
                                 "result": self.answer(message["method"], message.get("params"))}
                        conn.sendall(mqtt_publish(topic.replace("api_request", "api_response"), reply))
                elif kind == 14:  # DISCONNECT
                    return

    def stop(self):
        self.server.shutdown()
        self.server.server_close()
        self.udp.close()


def taken(port, kind=socket.SOCK_STREAM):
    with socket.socket(socket.AF_INET, kind) as s:
        try:
            s.bind(("127.0.0.1", port))
        except OSError as e:
            return e.errno == errno.EADDRINUSE
    return False


def job_commands_refused(t, client, what, state):
    for tool in ("print_pause", "print_resume", "print_stop"):
        t.refused(f"{tool} {what}: refused", lambda tool=tool: client.call(tool), code="printer_state", words=state)


def main():
    client, _session = orca_mcp.session_client()
    t = Checks()
    busy = [p for p, kind in ((FF_PORT, socket.SOCK_STREAM), (MQTT_PORT, socket.SOCK_STREAM), (DISCOVERY_PORT, socket.SOCK_DGRAM))
            if taken(p, kind)]
    if busy:
        print(f"SKIP ports {busy}, which the stub printers listen on, are taken", flush=True)
        return 0

    # ---- A Flashforge AD5X over its local API ----
    got = start(client, AD5X, process=AD5X_STD, filaments=[FF_PLA])
    t.equal("start: the AD5X", got["printer"], AD5X)
    client.call("settings_set", type="printer", values={"host_type": "flashforge", "print_host": "127.0.0.1",
                                                         "flashforge_serial_number": "", "printhost_apikey": ""})
    t.refused("printer_status, no serial number or check code: refused", lambda: client.call("printer_status"), code="no_credentials")
    t.refused("print_pause, no serial number or check code: refused", lambda: client.call("print_pause"), code="no_credentials")

    ff = StubFlashforge()
    try:
        client.call("settings_set", type="printer", values={"flashforge_serial_number": FF_SERIAL, "printhost_apikey": FF_CODE})
        idle = client.call("printer_status")
        t.equal("printer_status reads the AD5X through its print host, idle",
                (idle.get("source"), idle.get("host"), idle.get("name"), idle.get("state"), idle.get("job_state"), idle.get("printer_state")),
                ("print_host", "flashforge", AD5X, "IDLE", "idle", "ready"))
        t.equal("idle: the nozzle and bed temperatures, no chamber, slot 2 at the nozzle",
                (idle["temperatures"]["nozzles"], idle["temperatures"]["bed"], idle["temperatures"]["chamber"], idle.get("active_slot")),
                ([{"current": 219.5, "target": 0.0}], {"current": 60.0, "target": 0.0}, {"current": None, "target": None}, 2))
        job_commands_refused(t, client, "with no job", "idle")
        t.equal("the refused commands sent the stub nothing", ff.controls, [])

        ff.status = "printing"
        job = client.call("printer_status")
        t.equal("printing: RUNNING, its file, progress, layers and times",
                (job["state"], job["job_state"], job["file"], job["percent"], job["layer"], job["total_layers"],
                 job["elapsed_seconds"], job["remaining_seconds"]),
                ("RUNNING", "printing", "cube.gcode", 50, 20, 40, 600, 610))
        t.refused("print_resume while printing: refused", lambda: client.call("print_resume"), code="printer_state")
        paused = client.call("print_pause")
        t.equal("print_pause reaches the stub as jobCtl_cmd pause", (paused, ff.controls),
                ({"printer": AD5X, "state": "printing", "sent": True, "source": "print_host"}, [("jobCtl_cmd", "pause")]))
        t.equal("printer_status reads it paused", client.call("printer_status")["job_state"], "paused")
        t.refused("print_pause while paused: refused", lambda: client.call("print_pause"), code="printer_state", words="paused")
        client.call("print_resume")
        t.equal("print_resume reaches the stub as jobCtl_cmd continue", ff.controls[-1], ("jobCtl_cmd", "continue"))
        client.call("print_stop")
        t.equal("print_stop reaches the stub as jobCtl_cmd cancel", ff.controls[-1], ("jobCtl_cmd", "cancel"))
        t.equal("printer_status reads it stopped", (client.call("printer_status")["state"], client.call("printer_status")["job_state"]),
                ("FAILED", "stopped"))

        ff.refuse_code = True
        t.refused("printer_status, the check code refused: auth_failed", lambda: client.call("printer_status"), code="auth_failed")
        t.refused("print_stop, the check code refused: auth_failed", lambda: client.call("print_stop"), code="auth_failed")
        ff.refuse_code = False
    finally:
        ff.stop()
    t.refused("printer_status, nothing on port 8898: unreachable", lambda: client.call("printer_status"), code="unreachable")
    t.equal("the AD5X commands sent exactly pause, continue and cancel", [a for _, a in ff.controls], ["pause", "continue", "cancel"])

    # ---- An Elegoo Centauri Carbon 2 over its MQTT broker ----
    listed = client.call("preset_list", type="printer", include_uninstalled=True, query=CC2, limit=500)["items"]
    if not any(i["name"] == CC2 and i.get("installed", True) for i in listed):
        run(client, "printer_install", models=[CC2_MODEL], preset_changes="discard")
    t.equal("start: the CC2", start(client, CC2, process=CC2_STD, filaments=[CC2_PLA])["printer"], CC2)
    cc2 = StubCc2()
    try:
        client.call("settings_set", type="printer", values={"print_host": "127.0.0.1", "printhost_apikey": CC2_CODE})
        idle = client.call("printer_status")
        t.equal("printer_status reads the CC2 through its print host, idle",
                (idle.get("source"), idle.get("host"), idle.get("state"), idle.get("job_state"), idle.get("printer_state"),
                 idle.get("active_slot")),
                ("print_host", "elegoo_cc2", "IDLE", "idle", "1/0", None))
        job_commands_refused(t, client, "on the idle CC2", "idle")
        t.equal("the refused commands sent the CC2 stub nothing", cc2.methods, [])

        cc2.status, cc2.sub_status = 2, 2075
        job = client.call("printer_status")
        t.equal("printing: RUNNING, its file, progress, layer, times, temperatures and the active tray",
                (job["state"], job["file"], job["percent"], job["layer"], job["total_layers"], job["elapsed_seconds"],
                 job["remaining_seconds"], job["temperatures"]["nozzles"], job["active_slot"]),
                ("RUNNING", "cube.gcode", 37, 9, None, 300, 520, [{"current": 218.0, "target": 220.0}], 2))
        t.equal("print_pause reaches the stub as method 1021", (client.call("print_pause")["sent"], cc2.methods), (True, [1021]))
        t.equal("printer_status reads it paused", client.call("printer_status")["job_state"], "paused")
        client.call("print_resume")
        client.call("print_stop")
        t.equal("print_resume and print_stop reach the stub as 1023 and 1022", cc2.methods, [1021, 1023, 1022])
        t.equal("printer_status reads it stopped", client.call("printer_status")["job_state"], "stopped")

        client.call("settings_set", type="printer", values={"printhost_apikey": "not-the-code"})
        t.refused("printer_status, the access code refused: auth_failed", lambda: client.call("printer_status"), code="auth_failed")
    finally:
        cc2.stop()
    t.equal("the status reads and commands opened no dialog", dialogs(client), [])

    # ---- A print host that reports no job ----
    start(client, KLIPPER)
    client.call("settings_set", type="printer", values={"host_type": "octoprint", "print_host": "127.0.0.1:1"})
    status = client.call("printer_status")
    t.check("printer_status on an OctoPrint host: the Device tab's reply, not the print host's",
            status.get("source") is None and (status == {"connected": False} or status.get("reports") is False), status)
    t.refused("print_pause on an OctoPrint host: refused", lambda: client.call("print_pause"),
              code="printer_not_reporting" if status.get("connected") else "no_printer_connected")
    t.equal("the printer is the Klipper printer again", presets(client)["printer"], KLIPPER)
    return t.exit_code()


if __name__ == "__main__":
    sys.exit(main())
