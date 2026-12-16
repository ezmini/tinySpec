
"""No-hardware tests. Run with the package's embedded Python."""
import contextlib
import io
import pathlib
import struct
import sys
import tempfile
import unittest
import zlib

if len(sys.argv) < 2:
    raise SystemExit("Usage: python test_winflash.py <extracted package directory>")
ROOT = pathlib.Path(sys.argv.pop(1)).resolve()
sys.path.insert(0, str(ROOT / "tools"))
import device
import winflash


class FakeClient:
    port = "COM42"

    def __init__(self, sdk, header):
        self.a = type("Args", (), {"p": sdk["profile"]})()
        self.status = {"valid": True, "running": True, "app_id": 0x1001,
                       "app_version": header[19] - 1, "capacity": sdk["profile"]["app_region_size"],
                       "api": sdk["profile"]["api_version"], "capabilities": 63}
        self.device_identity = {"ram": sdk["ram_base"], "mode": 2}
        self.h = header
        self.pending = bytearray()
        self.commands = []
        self.product = {"product": "tinySpec"}
        self.break_write = False
        self.wrong_version = False

    def identity(self):
        return self.device_identity

    def verify_product(self, identity):
        return self.product

    def app_info(self):
        return dict(self.status)

    def stop(self):
        self.commands.append("stop")
        self.status["running"] = False

    def request(self, cmd, payload=b"", **kwargs):
        self.commands.append(cmd)
        if cmd == 0x41:
            self.expected_size, self.expected_crc = struct.unpack("<II", payload)
        elif cmd == 0x42:
            if self.break_write:
                raise TimeoutError("lost chunk acknowledgement")
            assert int.from_bytes(payload[:4], "little") == len(self.pending)
            self.pending.extend(payload[4:])
        elif cmd == 0x43:
            assert len(self.pending) == self.expected_size
            assert zlib.crc32(self.pending) & 0xFFFFFFFF == self.expected_crc
            self.status["app_version"] = self.h[19] - int(self.wrong_version)
        elif cmd == 0x44:
            self.status["running"] = True
        elif cmd != 0x47:
            raise AssertionError(f"unexpected command {cmd:#x}")


class FlashSafetyTests(unittest.TestCase):
    def setUp(self):
        self.sdk, self.header, self.data = winflash.load_package(ROOT)
        self.fake = FakeClient(self.sdk, self.header)
        self.out = io.StringIO()

    def flash(self, answer="FLASH"):
        with contextlib.redirect_stdout(self.out):
            return winflash.flash(self.fake, self.sdk, self.header, self.data, lambda _: answer)

    def test_success_reads_back_target_and_runs(self):
        self.assertTrue(self.flash())
        self.assertEqual(self.fake.pending, self.data)
        self.assertEqual(self.fake.commands[:2], ["stop", 0x41])
        self.assertEqual(self.fake.commands[-2:], [0x43, 0x44])
        self.assertEqual(self.fake.status["app_version"], self.header[19])
        self.assertTrue(self.fake.status["running"])

    def test_cancel_does_not_stop_or_write(self):
        self.assertFalse(self.flash("no"))
        self.assertFalse(self.fake.commands)

    def test_reject_iap_product_ram_and_downgrade_prewrite(self):
        variants = (
            lambda f: f.device_identity.update(mode=1),
            lambda f: setattr(f, "product", None),
            lambda f: f.device_identity.update(ram=0),
            lambda f: f.status.update(app_version=self.header[19] + 1),
            lambda f: f.status.update(capacity=255),
        )
        for change in variants:
            with self.subTest(change=change):
                self.fake = FakeClient(self.sdk, self.header)
                change(self.fake)
                with self.assertRaises(ValueError):
                    self.flash()
                self.assertFalse(self.fake.commands)

    def test_lost_chunk_ack_never_retries_write(self):
        self.fake.break_write = True
        with self.assertRaises(TimeoutError):
            self.flash()
        self.assertEqual(self.fake.commands, ["stop", 0x41, 0x42, 0x47])

    def test_wrong_commit_readback_is_not_started(self):
        self.fake.wrong_version = True
        with self.assertRaises(ValueError):
            self.flash()
        self.assertNotIn(0x44, self.fake.commands)

    def test_corruption_is_detected_before_serial(self):
        import json
        with tempfile.TemporaryDirectory() as d:
            target = pathlib.Path(d)
            for name in ("sdk.json", "winflash-package.json"):
                (target / name).write_bytes((ROOT / name).read_bytes())
            m = json.loads((ROOT / "winflash-package.json").read_bytes())
            (target / m["file"]).write_bytes(self.data[:-1] + bytes([self.data[-1] ^ 1]))
            with self.assertRaises(ValueError):
                winflash.load_package(target)

    def test_windows_exclusive_lock(self):
        with tempfile.TemporaryDirectory() as d:
            path = pathlib.Path(d) / "test.lock"
            with path.open("a+b") as a, path.open("a+b") as b:
                device.lock_port(a)
                with self.assertRaises(BlockingIOError):
                    device.lock_port(b)
            with path.open("a+b") as c:
                device.lock_port(c)


if __name__ == "__main__":
    unittest.main(verbosity=2)

