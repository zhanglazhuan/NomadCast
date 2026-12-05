"""Check the HTTP fixtures used to distinguish streaming from full downloads."""
import functools
from http.server import ThreadingHTTPServer
from pathlib import Path
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import Request, urlopen

from serve_m4a import M4AHandler


class FixtureServerTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.payload = bytes(range(256)) * 40
        Path(self.temp.name, "test.m4a").write_bytes(self.payload)

    def start(self, no_range=False):
        handler = functools.partial(M4AHandler, directory=self.temp.name, no_range=no_range)
        server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()

        def stop():
            server.shutdown()
            server.server_close()
            worker.join()

        self.addCleanup(stop)
        return f"http://127.0.0.1:{server.server_port}"

    def test_full_head_and_open_ended_range(self):
        base = self.start()
        with urlopen(base + "/test.m4a", timeout=3) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.read(), self.payload)
        with urlopen(Request(base + "/test.m4a", method="HEAD"), timeout=3) as response:
            self.assertEqual(int(response.headers["Content-Length"]), len(self.payload))
            self.assertEqual(response.read(), b"")
        with urlopen(Request(base + "/test.m4a", headers={"Range": "bytes=8000-"}), timeout=3) as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.headers["Content-Range"], "bytes 8000-10239/10240")
            self.assertEqual(response.read(), self.payload[8000:])

    def test_bounded_range_and_unsatisfiable_offset(self):
        base = self.start()
        with urlopen(Request(base + "/test.m4a", headers={"Range": "bytes=10-19"}), timeout=3) as response:
            self.assertEqual(response.read(), self.payload[10:20])
        with self.assertRaises(HTTPError) as raised:
            urlopen(Request(base + "/test.m4a", headers={"Range": "bytes=10240-"}), timeout=3)
        self.assertEqual(raised.exception.code, 416)
        raised.exception.close()

    def test_no_range_control_ignores_requested_offset(self):
        base = self.start(no_range=True)
        with urlopen(Request(base + "/test.m4a", headers={"Range": "bytes=8000-"}), timeout=3) as response:
            self.assertEqual(response.status, 200)
            self.assertIsNone(response.headers.get("Content-Range"))
            self.assertEqual(response.read(), self.payload)

    def test_path_escape_rejected(self):
        base = self.start()
        with self.assertRaises(HTTPError) as raised:
            urlopen(base + "/%2e%2e/outside.m4a", timeout=3)
        self.assertEqual(raised.exception.code, 404)
        raised.exception.close()


if __name__ == "__main__":
    unittest.main()
