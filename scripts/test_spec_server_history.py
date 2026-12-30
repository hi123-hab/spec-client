"""Check TeeHistorian tick alignment used by the server weapon assertions."""
import importlib.util
from pathlib import Path
import tempfile
import unittest


SPEC = importlib.util.spec_from_file_location('server_history', Path(__file__).with_name('avoid_freeze_server.py'))
HISTORY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(HISTORY)


def integer(value):
    negative = value < 0
    number = ~value if negative else value
    result = bytearray([(number & 63) | (64 if negative else 0)])
    number >>= 6
    while number:
        result[-1] |= 128
        result.append(number & 127)
        number >>= 7
    return bytes(result)


class ServerHistoryTests(unittest.TestCase):
    def test_shotgun_pull_counts_only_movement_towards_shooter_around_shot(self):
        ticks = [10, 42, 43, 46, 53]
        positions = [(350, 750), (336, 753), (341, 753), (346, 753), (432, 467)]
        self.assertEqual(HISTORY.shotgun_pull_distance(42, -512, positions, ticks), 0)
        self.assertEqual(HISTORY.shotgun_pull_distance(43, -512, positions, ticks), 10)
        self.assertEqual(HISTORY.shotgun_pull_distance(43, 512, positions, ticks), 0)
        self.assertEqual(HISTORY.shotgun_pull_distance(37, -512, positions, ticks), 0)

    def history(self, values):
        temporary = tempfile.TemporaryDirectory(prefix='spec-history-')
        self.addCleanup(temporary.cleanup)
        path = Path(temporary.name) / 'fixture.teehistorian'
        path.write_bytes(b'fixture-history!' + b'{}\0' + b''.join(integer(value) for value in values))
        return path

    def test_position_ticks_advance_with_player_order(self):
        path = self.history([-3, 0, 100, 200, -3, 1, 500, 200,
                             0, 10, 0, 1, 0, -30, -1])
        positions, inputs, ticks, position_ticks = HISTORY.read_history(path, with_position_ticks=True)
        self.assertEqual(positions, {0: [(100, 200), (110, 200)], 1: [(500, 200), (500, 170)]})
        self.assertEqual(position_ticks, {0: [0, 1], 1: [0, 1]})
        self.assertEqual(inputs, {})
        self.assertEqual(ticks, {})

    def test_input_ticks_share_position_clock(self):
        initial = [0, -512, 0, 0, 1, 0, 1, 3, 0, 0]
        delta = [0, 512, -512, 0, 1, 0, 0, 0, 0, 0]
        path = self.history([-3, 0, 100, 200, -3, 1, 500, 200,
                             -6, 1, *initial, 0, 0, 0, 1, 0, -30,
                             -5, 1, *delta, -2, 3, 0, 1, 0, -1])
        positions, inputs, ticks, position_ticks = HISTORY.read_history(path, with_position_ticks=True)
        self.assertEqual(ticks[1], [0, 1])
        self.assertEqual(inputs[1], [initial, [0, 0, -512, 0, 2, 0, 1, 3, 0, 0]])
        self.assertEqual(position_ticks[0], [0, 1, 5])
        self.assertEqual(positions[0][-1], (101, 200))

    def test_default_result_remains_backward_compatible(self):
        path = self.history([-3, 0, -4096, 8192, -1])
        result = HISTORY.read_history(path)
        self.assertEqual(len(result), 3)
        self.assertEqual(result[0], {0: [(-4096, 8192)]})

    def test_console_commands_keep_server_ticks_and_arguments(self):
        path = self.history([])
        payload = b''.join(integer(value) for value in [-10, -1, 128])
        payload += b'echo\0' + integer(1) + b'spec-test:idle\0'
        payload += integer(-2) + integer(39)
        payload += b''.join(integer(value) for value in [-10, -1, 128])
        payload += b'echo\0' + integer(1) + b'spec-test:enable\0' + integer(-1)
        path.write_bytes(path.read_bytes() + payload)
        events = []
        result = HISTORY.read_history(path, command_events=events)
        self.assertEqual(len(result), 3)
        self.assertEqual(events, [(0, -1, 128, 'echo', ['spec-test:idle']),
                                  (40, -1, 128, 'echo', ['spec-test:enable'])])

    def phase(self, first_hit=41, first_remote=20, enable=40, held_press=False):
        events = [(tick, -1, 128, 'echo', ['spec-test:' + label])
                  for tick, label in [(0, 'idle'), (enable, 'enable'), (80, 'disable')]]
        idle = [0] * 10
        idle[4] = int(held_press)
        hit = [0] * 10
        hit[4] = 1
        released = [0] * 10
        released[4] = 2
        return HISTORY.check_attack_phase(events, [0, 20, first_hit, first_hit + 1, 81],
                                           [idle, idle, hit, released, released], first_remote)

    def test_phase_accepts_delayed_remote_without_weakening_idle_window(self):
        marks, hits = self.phase(first_remote=30)
        self.assertEqual(marks['enable'] - marks['idle'], 40)
        self.assertEqual(hits[0][0], 41)

    def test_phase_rejects_attack_before_enable(self):
        with self.assertRaisesRegex(AssertionError, 'attack before enabling'):
            self.phase(first_hit=39)

    def test_phase_rejects_a_held_press_during_idle(self):
        with self.assertRaisesRegex(AssertionError, 'attack before enabling'):
            self.phase(held_press=True)

    def test_phase_requires_full_server_idle_window(self):
        with self.assertRaises(AssertionError):
            self.phase(enable=20)


if __name__ == '__main__':
    unittest.main()
