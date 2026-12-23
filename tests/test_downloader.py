"""Run the downloader against a local server.

Usage: python3 tests/test_downloader.py [path to ieee_oui_downloader]
"""

import http.server
import os
import subprocess
import sys
import tempfile
import threading
import unittest

BINARY = os.path.abspath(sys.argv.pop(1) if len(sys.argv) > 1 else "ieee_oui_downloader")
PATHS = {
    "/oui/oui.csv": "oui.csv",
    "/cid/cid.csv": "cid.csv",
    "/iab/iab.csv": "iab.csv",
    "/oui28/mam.csv": "mam.csv",
    "/oui36/oui36.csv": "oui36.csv",
}
HEADER = b"Registry,Assignment,Organization Name,Organization Address\r\n"


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.user_agents.append(self.headers.get("User-Agent", ""))
        status, headers, body = self.server.responses[self.path]
        self.send_response(status)
        for name, value in {"Content-Length": str(len(body)), **headers}.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class DownloaderTest(unittest.TestCase):
    def setUp(self):
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.user_agents = []
        self.server.responses = {
            path: (200, {}, HEADER + name.encode() + b"\r\n") for path, name in PATHS.items()
        }
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = directory.name
        self.base_url = f"http://127.0.0.1:{self.server.server_port}"

    def run_tool(self, *args):
        return subprocess.run(
            [BINARY, *(args or ("--base-url", self.base_url))],
            cwd=self.directory, capture_output=True, text=True, timeout=30,
        )

    def read(self, name):
        with open(os.path.join(self.directory, name), "rb") as file:
            return file.read()

    def write(self, name, content):
        with open(os.path.join(self.directory, name), "wb") as file:
            file.write(content)

    def assert_oui_rejected(self, response):
        """A bad oui.csv response keeps the old copy and does not stop the other files."""
        self.server.responses["/oui/oui.csv"] = response
        self.write("oui.csv", b"previous data")
        result = self.run_tool()
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("oui.csv: ", result.stderr)
        self.assertIn("1 of 5 files", result.stderr)
        self.assertNotIn("successfully", result.stdout)
        self.assertEqual(self.read("oui.csv"), b"previous data")
        self.assertEqual(sorted(os.listdir(self.directory)), sorted(PATHS.values()))

    def test_downloads_every_registry(self):
        self.write("oui.csv", b"previous data")
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result)
        self.assertEqual(sorted(os.listdir(self.directory)), sorted(PATHS.values()))
        for name in PATHS.values():
            self.assertEqual(self.read(name), HEADER + name.encode() + b"\r\n")

    def test_identifies_itself(self):
        self.run_tool()
        self.assertEqual(len(self.server.user_agents), len(PATHS))
        for agent in self.server.user_agents:
            self.assertTrue(agent.startswith("ieee_oui_downloader/"), agent)

    def test_http_error_keeps_existing_file(self):
        self.assert_oui_rejected((418, {}, b"<html>blocked</html>"))

    def test_error_page_keeps_existing_file(self):
        self.assert_oui_rejected((200, {}, b"<html>maintenance</html>"))

    def test_empty_response_keeps_existing_file(self):
        self.assert_oui_rejected((200, {}, b""))

    def test_truncated_download_keeps_existing_file(self):
        self.assert_oui_rejected((200, {"Content-Length": "5000"}, HEADER))

    def test_unencrypted_redirect_is_refused(self):
        self.assert_oui_rejected((302, {"Location": self.base_url + "/cid/cid.csv"}, b""))

    def test_base_url_may_end_with_a_slash(self):
        result = self.run_tool("--base-url", self.base_url + "/")
        self.assertEqual(result.returncode, 0, result)

    def test_failed_replacement_keeps_existing_path(self):
        os.mkdir(os.path.join(self.directory, "oui.csv"))
        result = self.run_tool()
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("could not replace", result.stderr)
        self.assertEqual(sorted(os.listdir(self.directory)), sorted(PATHS.values()))

    def test_reports_the_version_it_sends(self):
        result = self.run_tool("--version")
        self.assertEqual(result.returncode, 0)
        self.assertRegex(result.stdout, r"^ieee_oui_downloader \d+\.\d+\.\d+\n$")
        version = result.stdout.split()[1]
        self.run_tool()
        self.assertTrue(self.server.user_agents[0].startswith(f"ieee_oui_downloader/{version} "))

    def test_unknown_arguments_show_usage(self):
        result = self.run_tool("--help")
        self.assertEqual(result.returncode, 2)
        self.assertIn("Usage:", result.stderr)
        self.assertEqual(os.listdir(self.directory), [])


if __name__ == "__main__":
    unittest.main()
