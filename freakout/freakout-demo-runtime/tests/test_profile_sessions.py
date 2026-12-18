import unittest
from native.read_profile import sessions, select_session

START = '=== FreakOut session epoch=1 ===\n'
ROW = 'HotX86 #120 pc:self_us:calls 00644da0:103.5:4\n'


class ProfileSessions(unittest.TestCase):
    def test_following_failure(self):
        runs = sessions(['\n', START, ROW, START, 'Stopped at Present #0: guest allocation failed\n'])
        self.assertEqual(len(runs), 2)
        self.assertEqual(select_session(runs, None, 1, 120), (1, [ROW]))
        self.assertEqual(select_session(runs, 2, 1, 120)[0], 2)

    def test_repeated_frame(self):
        runs = sessions([START, ROW, START, ROW])
        self.assertEqual(select_session(runs, None, 1, 120), (2, [ROW]))
        self.assertEqual(select_session(runs, 1, 1, 120), (1, [ROW]))

    def test_legacy_and_range(self):
        runs = sessions([ROW])
        self.assertEqual(select_session(runs, None, 1, 120), (1, [ROW]))
        self.assertRaises(ValueError, select_session, runs, None, 121, 240)
