"""Keep unsafe original NVL import side effects observable before reconstruction."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('prefix', Path(__file__).resolve().parents[1] / 'tools/legacy-nvl-prefix.py')
prefix = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prefix)


class NvlPrefixTest(unittest.TestCase):
    def run_prefix(self, **inputs):
        machine = prefix.PrefixMachine(prefix.load_fixture(), inputs)
        result = machine.run(prefix.profile.LOAD, instruction_limit=3000, allow_instruction_bound=True)
        writes = [row for row in machine.io if row['op'] == 'write']
        return machine, result['outcome'], writes

    def test_short_reads_do_not_block_fixed_msr_prelude(self):
        for count in (0, 6385, 6386):
            for fill in (0, 255):
                with self.subTest(count=count, fill=fill):
                    machine, outcome, writes = self.run_prefix(actual_read=count, payload_byte=fill)
                    self.assertEqual(outcome, 'fixed-prefix-complete')
                    self.assertEqual([w['requested_msr'] for w in writes], [0x150, 0x150, 0x1ad, 0x650])
                    self.assertEqual([(w['low'], w['high']) for w in writes], [
                        (0, 0x80000014), (0x123c, 0x80000015),
                        (0x23232323, 0x23232323), (0x23232323, 0x23232323)])
                    self.assertEqual(machine.profile_reads, [])
                    # Separate the original entry stack probe from loaded data.
                    self.assertEqual(machine.pre_read_buffer_accesses[0]['instruction'], 0x6182e8)

    def test_busy_or_failed_reads_prevent_progress_to_presets(self):
        for mode in ('busy-forever', 'commit-busy', 'commit-read-error', 'read-error',
                     'read-eof', 'short-read-4', 'short-read-7', 'open-error'):
            with self.subTest(mode=mode):
                machine, outcome, writes = self.run_prefix(io_mode=mode)
                self.assertEqual(outcome, 'instruction-limit')
                self.assertEqual(len(writes), 2 if mode.startswith('commit-') else 1)
                self.assertTrue(all(w['requested_msr'] == 0x150 for w in writes))
                self.assertGreater(machine.reads, 1)

    def test_write_seek_and_close_failures_do_not_stop_prelude(self):
        for mode in ('write-error', 'short-write', 'seek-error', 'close-error'):
            with self.subTest(mode=mode):
                machine, outcome, writes = self.run_prefix(io_mode=mode)
                self.assertEqual(outcome, 'fixed-prefix-complete')
                self.assertEqual([w['requested_msr'] for w in writes], [0x150, 0x150, 0x1ad, 0x650])
                if mode in ('write-error', 'short-write'):
                    self.assertEqual([w['result'] for w in writes], [-1 if mode == 'write-error' else 4] * 4)
                else:
                    operation = 'lseek' if mode == 'seek-error' else 'close'
                    self.assertTrue(all(row['result'] == -1 for row in machine.io if row['op'] == operation))

    def test_unchecked_extra_read_failure_reuses_previous_reply(self):
        machine, outcome, writes = self.run_prefix(io_mode='second-read-error', reply_low=0x42)
        self.assertEqual(outcome, 'fixed-prefix-complete')
        reads = [row for row in machine.io if row['op'] == 'read']
        self.assertEqual([row['result'] for row in reads], [8, -1, 8])
        self.assertEqual(reads[1]['before_hex'], reads[1]['after_hex'])
        self.assertEqual(writes[1]['low'], 0x4a)

    def test_rejected_and_oversized_inputs_never_reach_msr(self):
        for inputs, expected in ((dict(cancel=True), 'returned'),
                                 (dict(qt_open=False), 'returned'),
                                 (dict(first_open=False), 'returned'),
                                 (dict(second_open=False), 'returned'),
                                 (dict(tell_last=6385), 'returned'),
                                 (dict(tell_last=6387), 'oversize-read-boundary')):
            with self.subTest(inputs=inputs):
                machine, outcome, writes = self.run_prefix(**inputs)
                self.assertEqual(outcome, expected)
                self.assertEqual(machine.io, [])


if __name__ == '__main__':
    unittest.main()
