import unittest

from parse_timings import summarize


class TimingTests(unittest.TestCase):
    def test_multiple_cycles(self):
        journal = [(t, "", "The system will suspend now!") for t in (1, 2, 3)]
        events = [(t, "QUIESCE_ENTER", {}) for t in (1.002, 2.001, 3.009)]
        result = summarize(events, journal)
        self.assertEqual(len(result["cycles"]), 3)
        self.assertEqual(result["summary"]["will_sleep_to_quiesce_ms"],
                         {"min": 1, "median": 2, "max": 9, "count": 3})
        self.assertEqual(summarize(events, journal[:1])["will_sleep_to_quiesce_ms"], 2)

    def test_missing_event_stays_in_its_cycle(self):
        journal = [(t, "", "The system will suspend now!") for t in (1, 2)]
        result = summarize([(2.001, "QUIESCE_ENTER", {})], journal)
        self.assertIsNone(result["cycles"][0]["t_quiesce_enter"])
        self.assertEqual(result["summary"]["will_sleep_to_quiesce_ms"]["count"], 1)
