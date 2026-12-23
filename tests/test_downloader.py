"""Run the downloader against a local server.

Usage: python3 tests/test_downloader.py [path to ieee_oui_downloader]
"""

import csv
import http.server
import io
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest

BINARY = os.path.abspath(sys.argv.pop(1) if len(sys.argv) > 1 else "ieee_oui_downloader")
PATHS = {
    "/oui/oui.csv": "oui.csv",
    "/cid/cid.csv": "cid.csv",
    "/iab/iab.csv": "iab.csv",
    "/oui28/mam.csv": "mam.csv",
    "/oui36/oui36.csv": "oui36.csv",
}
MODIFIED = "Wed, 23 Dec 2026 03:01:16 GMT"
MODIFIED_TIME = 1797994876
HEADER = b"Registry,Assignment,Organization Name,Organization Address\r\n"


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.user_agents.append(self.headers.get("User-Agent", ""))
        self.server.requests.append(self.path)
        failures = self.server.failures.get(self.path)
        status, headers, body = failures.pop(0) if failures else self.server.responses[self.path]
        self.send_response(status)
        for name, value in {"Content-Length": str(len(body)), **headers}.items():
            self.send_header(name, value)
        self.end_headers()
        pause = self.server.pauses.pop(self.path, None)
        if pause:
            self.wfile.write(body[:10])
            self.wfile.flush()
            pause()
            body = body[10:]
        try:
            self.wfile.write(body)
        except OSError:
            pass  # the downloader was interrupted

    def do_HEAD(self):
        self.server.checks.append(self.path)
        status, headers, body = self.server.responses[self.path]
        self.send_response(self.server.check_status or status)
        for name, value in {"Content-Length": str(len(body)), **headers}.items():
            self.send_header(name, value)
        self.end_headers()

    def log_message(self, *args):
        pass


class DownloaderTest(unittest.TestCase):
    def setUp(self):
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.user_agents = []
        self.server.requests = []
        self.server.checks = []
        self.server.failures = {}  # responses to send for a path before the normal one
        self.server.check_status = None  # overrides the status of header requests
        self.server.pauses = {}  # called once, halfway through the next response for a path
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

    def run_tool(self, *args, input=None):
        return subprocess.run(
            [BINARY, *(args or ("--base-url", self.base_url))],
            cwd=self.directory, capture_output=True, text=True, timeout=30, input=input,
        )

    def start_paused_run(self):
        """Start a run that waits halfway through oui.csv until the returned event is set."""
        reached, resume = threading.Event(), threading.Event()
        self.addCleanup(resume.set)
        self.server.pauses["/oui/oui.csv"] = lambda: (reached.set(), resume.wait(30))
        process = subprocess.Popen(
            [BINARY, "--base-url", self.base_url],
            cwd=self.directory, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.addCleanup(process.communicate)
        self.addCleanup(process.kill)
        self.assertTrue(reached.wait(30))
        return process, resume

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
        self.assertEqual(self.server.requests.count("/oui/oui.csv"), 1, "retried a lasting error")

    def test_error_page_keeps_existing_file(self):
        self.assert_oui_rejected((200, {}, b"<html>maintenance</html>"))

    def test_empty_response_keeps_existing_file(self):
        self.assert_oui_rejected((200, {}, b""))

    def test_truncated_download_keeps_existing_file(self):
        self.assert_oui_rejected((200, {"Content-Length": "5000"}, HEADER))
        self.assertEqual(self.server.requests.count("/oui/oui.csv"), 3)

    def test_temporary_failure_is_retried(self):
        self.server.failures["/oui/oui.csv"] = [(503, {}, b"busy")]
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result)
        self.assertIn("oui.csv: trying again in 2 seconds", result.stderr)
        self.assertEqual(self.read("oui.csv"), HEADER + b"oui.csv\r\n")
        self.assertEqual(self.server.requests.count("/oui/oui.csv"), 2)

    def test_waits_as_long_as_the_server_asks(self):
        self.server.failures["/oui/oui.csv"] = [(429, {"Retry-After": "3"}, b"")]
        started = time.monotonic()
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result)
        self.assertGreaterEqual(time.monotonic() - started, 3)

    def test_long_requested_delay_is_not_retried(self):
        self.assert_oui_rejected((503, {"Retry-After": "3600"}, b""))
        self.assertEqual(self.server.requests.count("/oui/oui.csv"), 1)

    def test_outage_does_not_delay_every_file(self):
        for path in PATHS:
            self.server.responses[path] = (503, {}, b"")
        result = self.run_tool()
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("5 of 5 files", result.stderr)
        self.assertEqual(len(self.server.requests), 3 + 4)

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

    def serve_modification_times(self):
        for path, name in PATHS.items():
            body = HEADER + name.encode() + b"\r\n"
            self.server.responses[path] = (200, {"Last-Modified": MODIFIED}, body)

    def assert_second_run_downloads(self, *paths, args=()):
        self.server.requests.clear()
        result = self.run_tool(*args, "--base-url", self.base_url)
        self.assertEqual(result.returncode, 0, result)
        self.assertEqual(self.server.requests, list(paths))
        self.assertEqual(sorted(os.listdir(self.directory)), sorted(PATHS.values()))
        for path, name in PATHS.items():
            self.assertEqual(self.read(name), self.server.responses[path][2])
        return result

    def set_time(self, name, seconds):
        os.utime(os.path.join(self.directory, name), (seconds, seconds))

    def test_unchanged_files_are_skipped(self):
        self.serve_modification_times()
        self.assertIn("downloaded successfully", self.run_tool().stdout)
        self.assertEqual(self.server.checks, [])
        for name in PATHS.values():
            self.assertEqual(os.stat(os.path.join(self.directory, name)).st_mtime, MODIFIED_TIME)
        result = self.assert_second_run_downloads()
        self.assertIn("All files are already up to date.", result.stdout)

    def test_changed_file_is_downloaded(self):
        self.serve_modification_times()
        self.run_tool()
        later = {"Last-Modified": "Thu, 24 Dec 2026 03:01:16 GMT"}
        self.server.responses["/oui/oui.csv"] = (200, later, HEADER + b"new.csv\r\n")
        result = self.assert_second_run_downloads("/oui/oui.csv")
        self.assertIn("All files downloaded successfully.", result.stdout)

    def test_modified_copies_are_downloaded(self):
        self.serve_modification_times()
        self.run_tool()
        self.write("oui.csv", HEADER + b"OUI.csv\r\n")  # same size, newer time
        self.set_time("oui.csv", MODIFIED_TIME + 86400)
        self.write("cid.csv", b"")
        self.set_time("cid.csv", MODIFIED_TIME)
        self.write("iab.csv", HEADER)  # same time, cut short
        self.set_time("iab.csv", MODIFIED_TIME)
        self.assert_second_run_downloads("/oui/oui.csv", "/cid/cid.csv", "/iab/iab.csv")

    def test_downloads_when_the_server_reports_no_time(self):
        self.run_tool()
        self.assert_second_run_downloads(*PATHS)

    def test_downloads_when_the_check_fails(self):
        self.serve_modification_times()
        self.run_tool()
        self.server.check_status = 405
        self.assert_second_run_downloads(*PATHS)

    def test_force_downloads_unchanged_files(self):
        self.serve_modification_times()
        self.run_tool()
        self.assert_second_run_downloads(*PATHS, args=("--force",))
        self.assertEqual(self.server.checks, [])

    def test_unexpected_not_modified_is_an_error(self):
        self.assert_oui_rejected((304, {}, b""))

    def test_simultaneous_runs_do_not_share_files(self):
        first, resume = self.start_paused_run()
        second = self.run_tool()
        self.assertEqual(second.returncode, 0, second)
        self.assertEqual(self.read("oui.csv"), HEADER + b"oui.csv\r\n")
        resume.set()
        _, errors = first.communicate(timeout=30)
        self.assertEqual(first.returncode, 0, errors)
        self.assertEqual(self.read("oui.csv"), HEADER + b"oui.csv\r\n")
        self.assertEqual(sorted(os.listdir(self.directory)), sorted(PATHS.values()))

    @unittest.skipIf(os.name == "nt", "needs POSIX signals")
    def test_interrupted_run_leaves_no_temporary_file(self):
        for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            with self.subTest(signal=number):
                self.write("oui.csv", b"previous data")
                process, resume = self.start_paused_run()
                self.assertEqual(len(os.listdir(self.directory)), 2)
                process.send_signal(number)
                process.communicate(timeout=30)
                resume.set()
                self.assertEqual(process.returncode, -number)
                self.assertEqual(os.listdir(self.directory), ["oui.csv"])
                self.assertEqual(self.read("oui.csv"), b"previous data")

    def run_lookup(self, *addresses, input=None):
        """Look up addresses in a small copy of the registries."""
        files = {
            "oui.csv": b'MA-L,286FB9,"Nokia Shanghai Bell Co., Ltd.","No.388 Ning Qiao Road,Shanghai "\r\n'
                       b"MA-L,C85CE2,IEEE Registration Authority,445 Hoes Lane\r\n"
                       b"MA-L,8C1F64,IEEE Registration Authority,445 Hoes Lane\r\n"
                       b"MA-L,080030,NETWORK RESEARCH CORPORATION,\r\nMA-L,080030,CERN,\r\n"
                       b"MA-L,111111,Private,\r\n"
                       b'MA-L,00005E,"\t The ""ICANN""\nTeam\x1b[31m",\r\n',
            "cid.csv": b"CID,EA2701,ACCE Technology Corp.,Hsinchu\r\n",
            "iab.csv": b"IAB,40D8550D7,Avant Technologies,Caguas\r\n",
            "mam.csv": b"MA-M,C85CE27,SYNERGY SYSTEMS,Faridabad\r\n",
            "oui36.csv": b"MA-S,8C1F64AFA,DATA ELECTRONIC DEVICES,Salem",  # no final line break
        }
        for name, rows in files.items():
            self.write(name, HEADER + rows)
        result = self.run_tool("--lookup", *addresses, input=input)
        self.assertEqual(self.server.checks + self.server.requests, [])
        return result

    def lookup(self, address, code=0):
        result = self.run_lookup(address)
        self.assertEqual(result.returncode, code, result)
        return result.stderr if code == 2 else result.stdout

    def test_lookup_accepts_every_notation(self):
        for address in ("28:6F:B9:12:34:56", "28-6f-b9-12-34-56", "286f.b912.3456", "286FB9123456",
                        "28:6F:B9", "286fb9"):
            with self.subTest(address=address):
                self.assertEqual(self.lookup(address), (
                    "Nokia Shanghai Bell Co., Ltd.\n"
                    "  Block:   28:6F:B9 (MA-L, 24 bits)\n"
                    "  Address: No.388 Ning Qiao Road,Shanghai\n"))

    def test_lookup_rejects_invalid_addresses(self):
        for address in ("", "28:6F", "286FB91234567", "28:6F:B9:12:34:5G", "2:8:6:F:B:9", "28:6F-B9:12:34:56",
                        "286F:B912:3456", "28:6F:B9:", ":28:6F:B9", "28::6F:B9", "28:6F:B91234",
                        "286FB9:12:34:56", "286FB912:34", "28.6F.B9"):
            with self.subTest(address=address):
                self.assertIn("Not a MAC address", self.lookup(address, code=2))

    def test_lookup_prefers_the_smallest_block(self):
        self.assertIn("DATA ELECTRONIC DEVICES\n  Block:   8C:1F:64:AF:A (MA-S, 36 bits)",
                      self.lookup("8C:1F:64:AF:A1:23"))
        self.assertIn("Avant Technologies\n", self.lookup("40:D8:55:0D:71:23"))
        self.assertIn("SYNERGY SYSTEMS\n  Block:   C8:5C:E2:7 (MA-M, 28 bits)", self.lookup("C8:5C:E2:7F:12:34"))
        self.assertNotIn("IEEE", self.lookup("C8:5C:E2:7F:12:34"))

    def test_lookup_of_a_divided_block(self):
        self.assertIn("Enter the full address", self.lookup("8C:1F:64"))
        output = self.lookup("8C:1F:64:00:00:00")
        self.assertIn("IEEE Registration Authority", output)
        self.assertNotIn("Enter the full address", output)

    def test_lookup_shows_every_owner(self):
        output = self.lookup("08:00:30:00:00:01")
        self.assertIn("NETWORK RESEARCH CORPORATION\n", output)
        self.assertIn("CERN\n", output)

    def test_lookup_of_special_addresses(self):
        self.assertIn("Private", self.lookup("11:11:11:00:00:00"))
        self.assertIn("ACCE", self.lookup("EA:27:01:00:00:00"))
        self.assertIn("ICANN", self.lookup("01:00:5E:00:00:FB"))  # multicast
        self.assertIn("locally administered", self.lookup("DA:A1:19:00:00:00", code=1))
        self.assertEqual(self.lookup("AC:DE:48:00:00:00", code=1), "AC:DE:48:00:00:00 is not registered.\n")

    def test_lookup_cleans_the_data(self):
        self.assertTrue(self.lookup("00:00:5E").startswith('The "ICANN" Team [31m\n'))

    def test_lookup_of_several_addresses(self):
        result = self.run_lookup("EA:27:01:00:00:00", "080030000001", "AC:DE:48:00:00:00", "EA2701")
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        acce = "ACCE Technology Corp.\n  Block:   EA:27:01 (CID, 24 bits)\n  Address: Hsinchu\n"
        self.assertEqual(result.stdout, (
            f"EA:27:01:00:00:00\n{acce}\n"
            "080030000001\nNETWORK RESEARCH CORPORATION\n  Block:   08:00:30 (MA-L, 24 bits)\n"
            "CERN\n  Block:   08:00:30 (MA-L, 24 bits)\n\n"
            "AC:DE:48:00:00:00 is not registered.\n\n"
            f"EA2701\n{acce}"))
        self.assertEqual(self.run_lookup("EA2701", "286FB9").returncode, 0)

    def test_lookup_continues_after_an_invalid_address(self):
        result = self.run_lookup("AC:DE:48:00:00:00", "nonsense", "EA2701")
        self.assertEqual(result.returncode, 2, result)
        self.assertIn("Not a MAC address, or shorter than 6 digits: nonsense\n", result.stderr)
        self.assertIn("EA2701\nACCE", result.stdout)

    def test_lookup_reads_addresses_from_standard_input(self):
        expected = self.run_lookup("EA2701", "286FB9").stdout
        for lines in ("EA2701\n286FB9\n", "EA2701\n286FB9", "\n  EA2701 \t\n\n 286FB9\n\n"):
            with self.subTest(lines=lines):
                result = self.run_lookup("-", input=lines)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, expected, ""))
        self.assertEqual(self.run_lookup("EA2701", "-", input="286FB9").stdout, expected)
        self.assertEqual(self.run_lookup("-", input="").returncode, 0)

        result = self.run_lookup("-", input="EA2701" + " " * 300 + "x\n" + "E" * 5000 + "\n\x1b[31m\n286FB9\n")
        self.assertEqual(result.returncode, 2, result)
        self.assertEqual(result.stderr.count("Not a MAC address"), 3, result.stderr)
        self.assertEqual(result.stdout, expected.split("\n\n")[1])
        self.assertEqual(self.run_lookup("-", input="EA2701" + " " * 5000).returncode, 0)
        self.assertNotIn("\x1b", result.stderr)

    def test_lookup_needs_every_file(self):
        self.run_tool()
        os.remove(os.path.join(self.directory, "oui36.csv"))
        result = self.run_tool("--lookup", "28:6F:B9:12:34:56")
        self.assertEqual(result.returncode, 2, result)
        self.assertIn("oui36.csv: missing or damaged", result.stderr)

    def test_reports_the_version_it_sends(self):
        result = self.run_tool("--version")
        self.assertEqual(result.returncode, 0)
        self.assertRegex(result.stdout, r"^ieee_oui_downloader \d+\.\d+\.\d+\n$")
        version = result.stdout.split()[1]
        self.run_tool()
        self.assertTrue(self.server.user_agents[0].startswith(f"ieee_oui_downloader/{version} "))

    def test_unknown_arguments_show_usage(self):
        for arguments in (["--unknown"], ["--dir"], ["--lookup"], ["--base-url"], ["--help", "--force"],
                          ["--lookup", "286FB9", "--force"], ["--format", "csv"],
                          ["--format"], ["--format", "xml", "--lookup", "286FB9"], ["--lookup", "286FB9", "--lookup", "286FB9"]):
            with self.subTest(arguments=arguments):
                result = self.run_tool(*arguments)
                self.assertEqual(result.returncode, 2)
                self.assertIn("Usage:", result.stderr)
                self.assertEqual(result.stdout, "")
                self.assertEqual(os.listdir(self.directory), [])

    def test_help_describes_every_option(self):
        result = self.run_tool("--help")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        for option in ("--dir", "--force", "--base-url", "--lookup", "--format", "--help", "--version"):
            self.assertRegex(result.stdout, rf"(?m)^  {option}\b.*  \S")

    def test_lookup_results_as_csv_and_json(self):
        nokia = ["found", "28:6F:B9", "24", "MA-L", "Nokia Shanghai Bell Co., Ltd.", "No.388 Ning Qiao Road,Shanghai"]
        none = [""] * 5
        expected = [
            ["286fb9123456"] + nokia,
            ["08:00:30:00:00:01", "found", "08:00:30", "24", "MA-L", "NETWORK RESEARCH CORPORATION", ""],
            ["08:00:30:00:00:01", "found", "08:00:30", "24", "MA-L", "CERN", ""],
            ["C85CE2", "divided", "C8:5C:E2", "24", "MA-L", "IEEE Registration Authority", "445 Hoes Lane"],
            ["40D8550D7123", "found", "40:D8:55:0D:7", "36", "IAB", "Avant Technologies", "Caguas"],
            ["00005E", "found", "00:00:5E", "24", "MA-L", 'The "ICANN" Team [31m', ""],
            ["000000000000", "not registered"] + none,
            ["020000000001", "locally administered"] + none,
            ['a "b", \\c', "invalid"] + none,
        ]
        addresses = list(dict.fromkeys(row[0] for row in expected))
        for source, input in ((addresses, None), (["-"], "\n".join(addresses))):
            with self.subTest(source=source):
                result = self.run_lookup(*source, "--format", "csv", input=input)
                self.assertEqual(result.returncode, 2, "one address is not valid")
                self.assertIn("Not a MAC address", result.stderr)
                rows = list(csv.reader(io.StringIO(result.stdout), strict=True))
                self.assertEqual(rows, [["entered", "status", "block", "bits", "registry", "owner", "address"]] + expected)

                result = self.run_lookup(*source, "--format", "json", input=input)
                self.assertEqual(result.returncode, 2)
                objects = json.loads(result.stdout)
                self.assertEqual(objects, [dict(zip(rows[0], [
                    int(value) if name == "bits" and value else value or None for name, value in zip(rows[0], row)
                ])) for row in expected])

        for address, code in (("286FB9", 0), ("000000", 1)):
            self.assertEqual(self.run_lookup(address, "--format", "json").returncode, code)
        self.assertEqual(self.run_lookup("-", "--format", "json", input="").stdout, "[]\n")
        self.assertEqual(self.run_lookup("286FB9", "--format", "text").stdout, self.lookup("286FB9"))

    def test_lookup_results_are_always_valid_text(self):
        # Truncated, overlong, surrogate and too large characters, control characters, and valid ones
        raw = (b"\xc3\n\xc0\xaf\n\xed\xa0\x80\n\xf5\x80\x80\x80\n\xf4\x90\x80\x80\n\xe0\x80\x80\n\xf0\x80\x80\x80\n"
               b"\x01x\x1b\n\xc3\xa9\n\xe2\x82\xac\n\xf0\x9f\x98\x80\n")
        bad = "\ufffd"
        expected = [bad, bad * 2, bad * 3, bad * 4, bad * 4, bad * 3, bad * 4, "x", "\u00e9", "\u20ac", "\U0001f600"]
        self.run_lookup("286FB9")  # writes the files
        for name, read in (("json", lambda text: [row["entered"] for row in json.loads(text)]),
                           ("csv", lambda text: [row[0] for row in csv.reader(io.StringIO(text))][1:])):
            result = subprocess.run([BINARY, "--format", name, "--lookup", "-"], input=raw,
                                    capture_output=True, cwd=self.directory, timeout=60)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(read(result.stdout.decode("utf-8")), expected)

    @unittest.skipUnless(os.path.exists("/dev/full"), "needs /dev/full")
    def test_results_that_cannot_be_written_are_an_error(self):
        self.run_lookup("286FB9")  # writes the files
        with open("/dev/full", "wb") as full:
            result = subprocess.run([BINARY, "--lookup", "286FB9"], stdout=full, stderr=subprocess.PIPE,
                                    cwd=self.directory, timeout=60)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"Standard output", result.stderr)

    def test_files_can_be_kept_in_another_folder(self):
        folder = os.path.join(self.directory, "registries")
        os.mkdir(folder)
        for path, (status, _, body) in self.server.responses.items():
            self.server.responses[path] = (status, {"Last-Modified": MODIFIED}, body)
        result = self.run_tool("--dir", "registries", "--base-url", self.base_url)
        self.assertEqual(result.returncode, 0, result)
        self.assertEqual(os.listdir(self.directory), ["registries"])
        self.assertEqual(sorted(os.listdir(folder)), sorted(PATHS.values()))
        self.assertIn("already up to date", self.run_tool("--dir", folder, "--base-url", self.base_url).stdout)

        self.assertIn("not registered", self.run_tool("--dir", folder, "--lookup", "28:6F:B9:12:34:56").stdout)
        self.assertEqual(self.run_tool("--lookup", "28:6F:B9:12:34:56").returncode, 2)

    def test_missing_folder_is_an_error(self):
        result = self.run_tool("--dir", "missing", "--base-url", self.base_url)
        self.assertEqual(result.returncode, 2, result)
        self.assertIn("missing: ", result.stderr)
        self.assertEqual((os.listdir(self.directory), self.server.requests), ([], []))


if __name__ == "__main__":
    unittest.main()
