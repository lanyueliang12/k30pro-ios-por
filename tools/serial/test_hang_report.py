"""Exercise the host report with synthetic serial records."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class HangReportTest(unittest.TestCase):
    def report(self, words, size, mark=1, extra=()):
        lines = [
            'STATES for fence=12',
            'DIAG DRAWMARK=%d' % mark,
            'DIAG IB fence=12 seg=1 off=0 -> 0xabc+%d dwords' % size,
            'DIAG IBW fence=12 seg=1 iova=0xabc off=0 w=' + words,
            *extra,
            'draworder cb 5 1:mesh#2(6)',
            'metal2vulkan: pass cb=5 color=1',
        ]
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp, 'capture.txt')
            log.write_text('\n'.join(lines), encoding='ascii')
            run = subprocess.run(
                [sys.executable, str(Path(__file__).with_name('tools_hang_report.py')), str(log)],
                text=True, capture_output=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        return run.stdout

    def test_complete_draw(self):
        output = self.report('70380003,0,0,6', 4)
        self.assertIn('draw the GPU stopped on: cb 5 #1 mesh', output)
        self.assertNotIn('incomplete', output)

    def test_cut_packets_keep_the_complete_prefix(self):
        for tail in ['70380003,0', '703d0003,0', '70470002', '70380005,0,0,7']:
            with self.subTest(tail=tail):
                output = self.report('70380003,0,0,6,' + tail, 10)
                self.assertIn('1 draws, 0 markers', output)
                self.assertIn('incomplete', output)
                self.assertNotIn('draw the GPU stopped on:', output)
                self.assertIn('pass cb=5 color=1', output)

    def test_short_draw_cannot_borrow_the_next_packets_words(self):
        output = self.report('70380001,0,70380003,0,0,6', 6)
        self.assertIn('0 draws', output)
        self.assertIn('incomplete', output)

    def test_missing_tail_at_packet_boundary_cannot_match_a_shorter_cb(self):
        output = self.report('70380003,0,0,6', 8)
        self.assertIn('incomplete', output)
        self.assertNotIn('draw the GPU stopped on:', output)

    def test_gap_or_damaged_line_does_not_create_commands(self):
        for line in ['off=0x8 w=70380003,0,0,6', 'off=0x4 w=70380003,0,0,?']:
            with self.subTest(line=line):
                output = self.report('70380003,0,0,6', 12, extra=[
                    'DIAG IBW fence=12 seg=1 iova=0xabc ' + line])
                self.assertIn('incomplete IB stream: 4 of 12', output)
                self.assertIn('1 draws, 0 markers', output)

    def test_contiguous_chunks_complete_a_split_packet(self):
        output = self.report('70380003,0,', 4, extra=[
            'DIAG IBW fence=12 seg=1 iova=0xabc off=0x2 w=0,6'])
        self.assertIn('draw the GPU stopped on: cb 5 #1 mesh', output)

    def test_out_of_range_drawmark(self):
        output = self.report('70380003,0,0,6', 4, mark=9)
        self.assertNotIn('previous draw:', output)
        self.assertIn('pass cb=5 color=1', output)


if __name__ == '__main__':
    unittest.main()
