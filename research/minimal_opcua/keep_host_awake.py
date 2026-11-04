"""Temporarily prevent automatic Windows sleep during a bounded campaign."""
import argparse
import ctypes
import os
from pathlib import Path
import time


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stop-file', type=Path, required=True)
    parser.add_argument('--duration', type=float, default=9000)
    args = parser.parse_args()
    if os.name != 'nt': parser.error('this fixture is Windows-specific')
    if not 0 < args.duration <= 10800: parser.error('duration must be in (0,10800] seconds')
    continuous, system_required = 0x80000000, 0x00000001
    function = ctypes.windll.kernel32.SetThreadExecutionState
    function.argtypes = [ctypes.c_uint32]
    function.restype = ctypes.c_uint32
    if not function(continuous | system_required): raise ctypes.WinError()
    print('Automatic sleep inhibited for this process lifetime; power plan unchanged', flush=True)
    end = time.monotonic() + args.duration
    try:
        while time.monotonic() < end and not args.stop_file.exists():
            time.sleep(.5)
    finally:
        function(continuous)
    print('Sleep inhibition released', flush=True)
