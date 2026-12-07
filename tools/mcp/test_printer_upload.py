#!/usr/bin/env python3
"""Checks printer_list_slots and printer_upload, the upload dialog's work without the dialog, against a stub of the
Flashforge local API inside the test process, and their refusals on hosts that have no slots or cannot be reached.
Its design is the test_printer_upload entry of tools/mcp/test-entries/windows_web.md.

    tools/mcp/orca_mcp.py launch
    tools/mcp/test_printer_upload.py

The Flashforge host reaches its local API on port 8898 of the printer's address, so the stub listens on
127.0.0.1:8898; where that port is taken the test prints SKIP and exits 0 without checking the stub's part. It starts
on the Flashforge AD5X 0.4 nozzle with Generic PLA @Flashforge and sets its print host as unsaved changes: with no
address both commands are refused no_print_host; with the address and no serial number printer_list_slots is refused
no_credentials; with the stub's credentials it reads the stub's four slots, and once the plate is sliced the plate's
filament with the slot the dialog would pick. printer_upload is refused not_sliced before slicing, and for each
mapping the dialog refuses; a good mapping uploads without printing, and the stub's request carries printNow false,
the IFS on and the mapping. The stub refusing the check code is auth_failed, and with the stub stopped the read is
unreachable. Last, on the Generic Klipper Printer with an address, printer_list_slots is refused slots_not_offered
and printer_upload host_not_supported. Nothing is sent to a real printer. Exits 0 when every check passes.
"""

import base64
import errno
import http.server
import json
import os
import socket
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import orca_mcp  # noqa: E402
from checks import KLIPPER, Checks, dialogs, presets, run, start, until  # noqa: E402

AD5X, AD5X_STD, FF_PLA = "Flashforge AD5X 0.4 nozzle", "0.20mm Standard @FF AD5X", "Generic PLA @Flashforge"
AD5X_MODEL = {"vendor": "Flashforge", "model": "Flashforge AD5X", "nozzles": ["0.4"]}
# Values for the stub only: no printer has them.
SERIAL, CHECK_CODE = "SNMCPTEST0001", "mcp-test-code"
PORT = 8898
# The stub's IFS: black PLA, white PLA, orange PETG and an empty slot.
SLOTS = [{"slotId": 1, "hasFilament": True, "materialName": "PLA", "materialColor": "#000000"},
         {"slotId": 2, "hasFilament": True, "materialName": "PLA", "materialColor": "#FFFFFF"},
         {"slotId": 3, "hasFilament": True, "materialName": "PETG", "materialColor": "#F88D36"},
         {"slotId": 4, "hasFilament": False, "materialName": "", "materialColor": ""}]
ENDED = ("completed", "error", "cancelled")


class StubFlashforge:
    """The Flashforge local API's two requests the commands make: POST /detail, answered with SLOTS when the serial
    number and check code are the test's (else with a non-zero code, as a printer refusing them), and POST
    /uploadGcode, whose headers it keeps and answers code 0."""

    def __init__(self):
        self.uploads = []  # the headers of each upload, lower-cased names
        self.refuse_code = False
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

            def read_body(self):
                if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
                    body = b""
                    while True:
                        size = int(self.rfile.readline().split(b";")[0], 16)
                        chunk = self.rfile.read(size + 2)[:size]
                        if size == 0:
                            return body
                        body += chunk
                return self.rfile.read(int(self.headers.get("Content-Length", 0)))

            def do_POST(self):
                body = self.read_body()
                if self.path == "/detail":
                    sent = json.loads(body or b"{}")
                    if stub.refuse_code or sent.get("serialNumber") != SERIAL or sent.get("checkCode") != CHECK_CODE:
                        return self.reply({"code": 1, "message": "check code error"})
                    return self.reply({"code": 0, "detail": {"hasMatlStation": True,
                                                             "matlStationInfo": {"slotCnt": 4, "slotInfos": SLOTS}}})
                if self.path == "/uploadGcode":
                    stub.uploads.append({k.lower(): v for k, v in self.headers.items()})
                    return self.reply({"code": 0, "message": "Success"})
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def stop(self):
        self.server.shutdown()
        self.server.server_close()


def port_taken():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        try:
            s.bind(("127.0.0.1", PORT))
        except OSError as e:
            return e.errno == errno.EADDRINUSE
    return False


def row_of(reply):
    """The upload queue's row a printer_upload reply gives, or None."""
    return reply.get("upload") if isinstance(reply, dict) else None


def main():
    client, _session = orca_mcp.session_client()
    t = Checks()
    if port_taken():
        print(f"SKIP port {PORT}, which the Flashforge local API uses, is taken: the stub cannot listen there", flush=True)
        return 0

    # ---- Start: the AD5X, installed first when the folder lacks it ----
    listed = client.call("preset_list", type="printer", include_uninstalled=True, query=AD5X, limit=500)["items"]
    if not any(i["name"] == AD5X and i.get("installed", True) for i in listed):
        run(client, "printer_install", models=[AD5X_MODEL], preset_changes="discard")
    got = start(client, AD5X, process=AD5X_STD, filaments=[FF_PLA])
    t.equal("start: the AD5X with its standard process and Generic PLA",
            (got["printer"], got["process"], got["filaments"]), (AD5X, AD5X_STD, [FF_PLA]))
    before = len(client.call("app_state")["uploads"])

    # ---- No print host ----
    client.call("settings_set", type="printer", values={"host_type": "flashforge", "print_host": "",
                                                         "flashforge_serial_number": "", "printhost_apikey": ""})
    t.refused("printer_list_slots, no address: refused", lambda: client.call("printer_list_slots"), code="no_print_host")
    t.refused("printer_upload, no address: refused", lambda: client.call("printer_upload"), code="no_print_host")

    # ---- An address and no credentials ----
    client.call("settings_set", type="printer", values={"print_host": "127.0.0.1"})
    t.refused("printer_list_slots, no serial number or check code: refused", lambda: client.call("printer_list_slots"),
              code="no_credentials")
    t.refused("printer_upload, no serial number or check code: refused", lambda: client.call("printer_upload"),
              code="host_not_supported")

    stub = StubFlashforge()
    try:
        client.call("settings_set", type="printer", values={"flashforge_serial_number": SERIAL, "printhost_apikey": CHECK_CODE})

        # ---- The slots, before and after slicing ----
        read = client.call("printer_list_slots")
        t.equal("printer_list_slots reads the stub's IFS", (read.get("kind"), read.get("material_station")), ("flashforge_ifs", True))
        t.equal("the four slots, numbered as the printer numbers them",
                [(s["slot"], s["loaded"], s["material"], s["color"]) for s in read.get("slots", [])],
                [(s["slotId"], s["hasFilament"], s["materialName"], s["materialColor"]) for s in SLOTS])
        t.equal("before slicing the plate lists no filaments", read.get("filaments"), [])

        run(client, "object_add_handy_model", model="orca_cube")
        t.refused("printer_upload before slicing: refused", lambda: client.call("printer_upload"), code="not_sliced")
        run(client, "plate_slice")
        plate = client.call("printer_list_slots")["filaments"]
        t.check("once sliced, filament 1 is the plate's PLA, with the PLA slot nearest its colour suggested",
                len(plate) == 1 and plate[0]["filament"] == 1 and plate[0]["type"] == "PLA" and plate[0]["suggested_slot"] in (1, 2),
                plate)

        # ---- Mappings the dialog refuses ----
        for name, mapping, code in [("a PETG slot for a PLA filament", [{"filament": 1, "slot": 3}], "material_mismatch"),
                                    ("the empty slot", [{"filament": 1, "slot": 4}], "empty_slot"),
                                    ("a slot the printer lacks", [{"filament": 1, "slot": 9}], "no_such_slot"),
                                    ("a filament the plate does not use", [{"filament": 1, "slot": 1}, {"filament": 2, "slot": 2}],
                                     "no_such_filament"),
                                    ("no slot for filament 1", [], "unmapped_filament")]:
            t.refused(f"printer_upload with {name}: refused", lambda m=mapping: client.call("printer_upload", mapping=m), code=code)
        t.refused("printer_upload with a mapping and the IFS off: refused",
                  lambda: client.call("printer_upload", use_ifs=False, mapping=[{"filament": 1, "slot": 1}]), code="mapping_not_offered")
        t.equal("the refused uploads queued nothing and the stub got nothing",
                (len(client.call("app_state")["uploads"]), stub.uploads), (before, []))

        # ---- An upload without printing ----
        done = client.await_job(client.call("printer_upload", filename="mcp_upload.gcode.3mf", leveling=False,
                                            mapping=[{"filament": 1, "slot": 2}]))
        row = row_of(done)
        t.check("the upload completes and is a row of app_state.uploads",
                row is not None and row["state"] == "completed" and row["id"] == before + 1, done)
        t.equal("the reply gives the mapping sent and start_print", (done.get("mapping"), done.get("start_print")),
                ([{"filament": 1, "slot": 2}], False))
        sent = stub.uploads[-1] if stub.uploads else {}
        t.equal("the stub got it not to print, without leveling, from the IFS",
                (sent.get("printnow"), sent.get("levelingbeforeprint"), sent.get("usematlstation"), sent.get("gcodetoolcnt")),
                ("false", "false", "true", "1"))
        mappings = json.loads(base64.b64decode(sent.get("materialmappings", "")) or b"[]")
        t.equal("the stub got filament 1 (tool 0) onto slot 2", [(m["toolId"], m["slotId"]) for m in mappings], [(0, 2)])
        t.equal("the upload opened no dialog", dialogs(client), [])

        # ---- The printer refusing the check code ----
        stub.refuse_code = True
        t.refused("printer_list_slots, the check code refused: auth_failed", lambda: client.call("printer_list_slots"), code="auth_failed")
        stub.refuse_code = False
    finally:
        stub.stop()

    # ---- Nothing listening ----
    t.refused("printer_list_slots, nothing on port 8898: unreachable", lambda: client.call("printer_list_slots"), code="unreachable")
    t.equal("the refused read opened no dialog", dialogs(client), [])

    # ---- A print host with no slots ----
    start(client, KLIPPER)
    client.call("settings_set", type="printer", values={"host_type": "octoprint", "print_host": "127.0.0.1:1"})
    t.refused("printer_list_slots on an OctoPrint host: refused", lambda: client.call("printer_list_slots"), code="slots_not_offered")
    t.refused("printer_upload on an OctoPrint host: refused", lambda: client.call("printer_upload"), code="host_not_supported")
    t.equal("the printer is the Klipper printer again", presets(client)["printer"], KLIPPER)
    return t.exit_code()


if __name__ == "__main__":
    sys.exit(main())
