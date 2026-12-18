import socket
import io
import unittest
from unittest.mock import Mock, call, patch

from qmp import QMPClient, cmd_scan_file


class ScanTests(unittest.TestCase):
    def test_self_overlap_at_boundary(self):
        data = b"x" * (1024 * 1024 - 3) + b"aaaaa"
        args = Mock(file="unused", pattern="aaa", chunk_mb=1, json=False)
        with patch("builtins.open", return_value=io.BytesIO(data)), patch("builtins.print") as output:
            cmd_scan_file(args)
        output.assert_called_once_with(1)


class WaitEventTests(unittest.TestCase):
    def test_quiet_second_then_event(self):
        client = QMPClient("unused")
        event = {"event": "WAKEUP"}
        client._read_msg = Mock(side_effect=[socket.timeout(), event])
        with patch("qmp.time.monotonic", side_effect=[0, 0, 1]):
            self.assertEqual(client.wait_event("WAKEUP", 1.5), event)
        self.assertEqual(client._read_msg.call_args_list, [call(timeout=1), call(timeout=0.5)])

    def test_quiet_until_deadline(self):
        client = QMPClient("unused")
        client._read_msg = Mock(side_effect=socket.timeout)
        with patch("qmp.time.monotonic", side_effect=[0, 0, 1, 2]):
            with self.assertRaisesRegex(TimeoutError, "WAKEUP"):
                client.wait_event("WAKEUP", 2)
        self.assertEqual(client._read_msg.call_count, 2)


if __name__ == "__main__":
    unittest.main()
