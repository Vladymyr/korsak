import unittest

from unittest.mock import Mock, patch

from control import vm_running
from scenarios import hibernate_result, resume_lines, slow_quiesce_passed, withheld_notifications


LOG = (b"EVENT=QUIESCE_RETURN cycle=1 return=true elapsed_awake_ms=5000\n"
       b"EVENT=RESUME_ENTER cycle=1 result=FAILED\n"
       b"EVENT=RESUME_VERIFY cycle=1 all_zero=1 secret_intact=0 control_intact=1\n")


class ProbeTests(unittest.TestCase):
    def test_compressed_hiberfile_is_inconclusive(self):
        evidence = {"resume": "OK", "hiberfil": "compressed.sys",
                    "counts": {"secret": 0, "control": 1}}
        self.assertEqual(hibernate_result(evidence, True), "INCONCLUSIVE")
        evidence["dump"] = "ram.elf"
        self.assertEqual(hibernate_result(evidence, True), "PASS")
        evidence["counts"]["secret"] = 1
        self.assertEqual(hibernate_result(evidence, True), "FAIL")

    def test_withheld(self):
        log = (b"EVENT=READY pid=10 last_sanitize=NONE\n"
               b"EVENT=OS_NOTIFY event=4 tid=1 delivered=0\n"
               b"EVENT=POLL_SANITIZE last_sanitize=UNKNOWN\n")
        self.assertTrue(withheld_notifications(log))
        for bad in (log.replace(b"NONE", b"UNKNOWN"), log.replace(b"delivered=0", b"delivered=1"),
                    log.replace(b"event=4", b"event=7")):
            self.assertFalse(withheld_notifications(bad))

    def test_stale_pid(self):
        pidfile = Mock()
        pidfile.read_text.return_value = "1234"
        with patch("control.os.kill", side_effect=ProcessLookupError):
            self.assertFalse(vm_running(pidfile))

    def test_late_wipe(self):
        counts = {"secret": 10, "control": 1}
        result, _, valid = resume_lines(LOG, 1)
        self.assertTrue(slow_quiesce_passed(counts, result, valid, LOG))
        for log in (LOG.replace(b"elapsed_awake_ms=5000", b"elapsed_awake_ms=0"), LOG + b"EVENT=ERROR cycle=1\n", LOG.replace(b"all_zero=1", b"all_zero=0"),
                    LOG.replace(b"control_intact=1", b"control_intact=0"),
                    LOG.split(b"EVENT=RESUME_VERIFY")[0]):
            with self.subTest(log=log):
                result, _, valid = resume_lines(log, 1)
                self.assertFalse(slow_quiesce_passed(counts, result, valid, log))

    def test_refusal(self):
        log = LOG.replace(b"true", b"false").replace(b"all_zero=1 secret_intact=0",
                                                     b"all_zero=0 secret_intact=1")
        self.assertTrue(resume_lines(log, 1, refuse=True)[2])
        self.assertFalse(resume_lines(log, 1)[2])
        self.assertFalse(resume_lines(log + b"EVENT=ERROR\n", 1, refuse=True)[2])


if __name__ == "__main__":
    unittest.main()
