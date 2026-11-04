"""Bounded continuous USB console capture for a complete hardware campaign."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import time

import serial


def capture(args):
    args.output.parent.mkdir(parents=True, exist_ok=True)
    status_path = args.output.with_suffix('.status.json')
    events_path = args.output.with_suffix('.events.jsonl')
    if any(path.exists() for path in (args.output, status_path, events_path)):
        raise ValueError('capture output already exists; evidence preserved')
    total = 0
    state = 'complete'
    console = None
    deadline = time.monotonic() + args.duration
    def stamp(): return datetime.now(timezone.utc).isoformat()
    try:
        with args.output.open('xb') as raw, events_path.open('x', encoding='utf-8') as events:
            while time.monotonic() < deadline:
                if args.stop_file and args.stop_file.exists():
                    state = 'stopped'
                    break
                try:
                    if console is None:
                        console = serial.Serial(args.port, 115200, timeout=.2)
                        events.write(json.dumps({'utc':stamp(), 'event':'connected', 'port':args.port}) + '\n')
                        events.flush()
                    chunk = console.read(4096)
                    if chunk:
                        if total + len(chunk) > 8 * 1024 * 1024:
                            state = 'exhausted'
                            break
                        total += len(chunk)
                        raw.write(chunk)
                        raw.flush()
                        events.write(json.dumps({'utc':stamp(), 'event':'data', 'text':chunk.decode(errors='replace')}) + '\n')
                        events.flush()
                except (OSError, serial.SerialException):
                    if console is not None:
                        events.write(json.dumps({'utc':stamp(), 'event':'disconnected'}) + '\n')
                        events.flush()
                        try: console.close()
                        except Exception: pass
                    console = None
                    time.sleep(.2)
    finally:
        if console: console.close()
        if total == 0 and state != 'exhausted': state = 'unavailable'
        with status_path.open('x', encoding='utf-8') as status:
            json.dump({'utc':stamp(), 'state':state, 'bytes':total}, status, indent=2)
    print('Console capture',state,total,'bytes',flush=True)
    return 0 if state in ('complete', 'stopped') else 1


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM6')
    parser.add_argument('--duration',type=float,default=9000)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--stop-file',type=Path)
    args = parser.parse_args()
    if not 0 < args.duration <= 10800: parser.error('duration must be in (0,10800] seconds')
    raise SystemExit(capture(args))
