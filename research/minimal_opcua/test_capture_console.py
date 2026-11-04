import argparse
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import capture_console


class CaptureEvidenceTests(unittest.TestCase):
    def test_status_collision_preserves_existing_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'console.log'
            status = output.with_suffix('.status.json')
            status.write_text('prior evidence', encoding='utf-8')
            stop = mock.Mock()
            stop.exists.return_value = True
            args = argparse.Namespace(output=output, duration=1, stop_file=stop, port='unused')
            # Simulate a status file appearing after the initial precheck.
            with mock.patch.object(Path, 'exists', return_value=False):
                with self.assertRaises(FileExistsError):
                    capture_console.capture(args)
            self.assertEqual(status.read_text(encoding='utf-8'), 'prior evidence')


if __name__ == '__main__':
    unittest.main()
