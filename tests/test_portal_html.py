"""Regression tests for the embedded parent portal HTML (robi_portal_html.h).

Verifies that saved WiFi SSIDs and voice search results are rendered via DOM
APIs and addEventListener closures so HTML entities, quotes, tags, and
backslashes cannot break out into inline JavaScript execution.
"""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import threading
import unittest
from urllib.parse import urlparse

from playwright.sync_api import sync_playwright

REPO_ROOT = Path(__file__).resolve().parent.parent
PORTAL_HEADER = REPO_ROOT / "firmware" / "robi" / "robi_portal_html.h"

ENTITY_XSS_SSID = 'a&quot;);MARKER()//'
EDGE_CASE_SSIDS = [
    ENTITY_XSS_SSID,
    'Cafe "O\'Brien" \\ &#34;',
    '<img src=x onerror=MARKER()>',
    'רשת-🏠-日本語',
]
VOICE_XSS_ID = "v');MARKER();//"


def extract_portal_html() -> str:
    src = PORTAL_HEADER.read_text(encoding="utf-8")
    match = re.search(r'R"ROBIHTML\((.*?)\)ROBIHTML"', src, re.DOTALL)
    if not match:
        raise AssertionError("Could not extract kPortalHtml from robi_portal_html.h")
    return match.group(1)


class _PortalTestServer:
    def __init__(self, html: str):
        self.html = html
        self.saved_ssids = ["HomeWiFi", ENTITY_XSS_SSID]
        self.active_ssid = "HomeWiFi"
        self.voices = [
            {
                "id": VOICE_XSS_ID,
                "name": "Malicious <Voice>",
                "lang": "he-IL",
                "accent": "IL",
                "gender": "Neutral",
                "pitch": "Mid",
                "studio": True,
                "desc": "<b>desc</b>",
            }
        ]
        self.control_payloads = []
        server_state = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, format, *args):  # noqa: A002
                pass

            def _send_json(self, obj, status=200):
                body = json.dumps(obj).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                path = urlparse(self.path).path
                if path == "/":
                    body = server_state.html.encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif path == "/api/config":
                    self._send_json(
                        {
                            "bot_name": "רובי",
                            "persona_mode": "hybrid",
                            "preferred_model": "auto",
                            "voice": "Puck",
                            "language": "he-IL",
                            "has_key": True,
                            "key_hint": "AIza...1234",
                            "theme": "cyber_cyan",
                            "face_style": "cyber_visor",
                            "custom_topics": [],
                            "kids": [],
                        }
                    )
                elif path == "/api/status":
                    self._send_json(
                        {
                            "ssid": server_state.active_ssid,
                            "rssi": -48,
                            "ip": "192.168.1.42",
                            "active_model": "gemini-live-1",
                            "battery": 95,
                            "charging": False,
                            "saved_ssids": list(server_state.saved_ssids),
                            "models": [],
                            "memories": [],
                        }
                    )
                elif path == "/api/voices":
                    self._send_json(
                        {
                            "voices": list(server_state.voices),
                            "next_page_token": "",
                        }
                    )
                else:
                    self.send_error(404)

            def do_POST(self):
                path = urlparse(self.path).path
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length else b"{}"
                if path == "/api/control":
                    payload = json.loads(raw.decode("utf-8"))
                    server_state.control_payloads.append(payload)
                    self._send_json({"ok": True})
                else:
                    self._send_json({"ok": True})

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self._thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()


class PortalHtmlSecurityTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.html = extract_portal_html()
        cls.server = _PortalTestServer(cls.html)
        cls.server.start()
        cls.pw = sync_playwright().start()
        launch_kwargs = {"headless": True, "args": ["--no-sandbox"]}
        if os.path.exists("/usr/bin/google-chrome"):
            launch_kwargs["executable_path"] = "/usr/bin/google-chrome"
        cls.browser = cls.pw.chromium.launch(**launch_kwargs)

    @classmethod
    def tearDownClass(cls):
        cls.browser.close()
        cls.pw.stop()
        cls.server.stop()

    def setUp(self):
        self.server.control_payloads.clear()
        self.server.active_ssid = "HomeWiFi"
        self.server.saved_ssids = ["HomeWiFi", ENTITY_XSS_SSID]

    def _new_page(self):
        page = self.browser.new_page()
        page.add_init_script(
            "window.__ROBI_MARKER_CALLED = false; "
            "window.MARKER = function() { window.__ROBI_MARKER_CALLED = true; };"
        )
        return page

    def test_saved_wifi_entity_payload_is_inert_on_connect_and_remove(self):
        page = self._new_page()
        try:
            page.goto(f"http://127.0.0.1:{self.server.port}/", wait_until="networkidle")
            page.wait_for_selector("#wifiListWrap button.btn-sec")

            # Verify no inline onclick attributes exist on rendered WiFi buttons.
            inline_onclicks = page.locator("#wifiListWrap [onclick]").count()
            self.assertEqual(inline_onclicks, 0)

            # Click Connect on the entity-payload SSID row.
            connect_btn = page.locator("#wifiListWrap button.btn-sec").first
            connect_btn.click()
            page.wait_for_timeout(150)

            self.assertTrue(page.evaluate("window.__ROBI_MARKER_CALLED === false"))
            self.assertTrue(
                any(
                    p.get("connect_wifi_ssid") == ENTITY_XSS_SSID
                    for p in self.server.control_payloads
                ),
                f"Expected connect_wifi_ssid={ENTITY_XSS_SSID!r} in {self.server.control_payloads!r}",
            )

            # Click Remove on the entity-payload SSID row (second row).
            remove_btn = page.locator("#wifiListWrap > div").nth(1).locator("button.btn-danger")
            remove_btn.click()
            page.wait_for_timeout(150)

            self.assertTrue(page.evaluate("window.__ROBI_MARKER_CALLED === false"))
            self.assertTrue(
                any(
                    p.get("remove_wifi_ssid") == ENTITY_XSS_SSID
                    for p in self.server.control_payloads
                ),
                f"Expected remove_wifi_ssid={ENTITY_XSS_SSID!r} in {self.server.control_payloads!r}",
            )
        finally:
            page.close()

    def test_saved_wifi_edge_case_ssids_and_empty_list(self):
        self.server.saved_ssids = ["HomeWiFi"] + EDGE_CASE_SSIDS
        page = self._new_page()
        try:
            page.goto(f"http://127.0.0.1:{self.server.port}/", wait_until="networkidle")
            rows = page.locator("#wifiListWrap > div")
            self.assertEqual(rows.count(), 1 + len(EDGE_CASE_SSIDS))

            # No injected <img> elements from '<img src=x onerror=MARKER()>'
            self.assertEqual(page.locator("#wifiListWrap img").count(), 0)

            # Active network row has active badge and no Connect button.
            active_row = rows.nth(0)
            self.assertIn("HomeWiFi", active_row.locator("span").text_content())
            self.assertIn("(מחובר כעת)", active_row.locator("span").text_content())
            self.assertEqual(active_row.locator("button.btn-sec").count(), 0)
            self.assertEqual(active_row.locator("button.btn-danger").count(), 1)

            # Each edge-case SSID renders verbatim and posts verbatim on Connect click.
            for idx, ssid in enumerate(EDGE_CASE_SSIDS, start=1):
                row = rows.nth(idx)
                label_text = row.locator("span").text_content()
                self.assertIn(ssid, label_text)
                row.locator("button.btn-sec").click()
                page.wait_for_timeout(100)
                self.assertTrue(
                    any(
                        p.get("connect_wifi_ssid") == ssid
                        for p in self.server.control_payloads
                    ),
                    f"Missing connect_wifi_ssid={ssid!r} in {self.server.control_payloads!r}",
                )

            self.assertTrue(page.evaluate("window.__ROBI_MARKER_CALLED === false"))

            # Empty saved_ssids clears #wifiListWrap.
            page.evaluate("renderSavedWifi({ssid: 'HomeWiFi', saved_ssids: []})")
            self.assertEqual(page.locator("#wifiListWrap > *").count(), 0)
            self.assertEqual(page.locator("#wifiListWrap").text_content(), "")
        finally:
            page.close()

    def test_voice_results_single_quote_payload_is_inert(self):
        page = self._new_page()
        try:
            page.goto(f"http://127.0.0.1:{self.server.port}/", wait_until="networkidle")
            page.click("#voiceLibBox > summary")
            page.click("#vlSearchBtn")
            page.wait_for_selector("#vlResults .vl-item")

            self.assertEqual(page.locator("#vlResults [onclick]").count(), 0)
            self.assertEqual(page.locator("#vlResults b").count(), 0)

            item = page.locator("#vlResults .vl-item").first
            item.click()
            page.wait_for_timeout(100)

            self.assertTrue(page.evaluate("window.__ROBI_MARKER_CALLED === false"))
            self.assertEqual(page.input_value("#voiceIdInput"), VOICE_XSS_ID)
            self.assertIn("sel", item.get_attribute("class") or "")
        finally:
            page.close()


if __name__ == "__main__":
    unittest.main()
