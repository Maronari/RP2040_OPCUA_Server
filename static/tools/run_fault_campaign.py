"""Run the native T6 campaign. Publish evidence only after every check passes."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from check_fault_isolation import check

TOOLS = Path(__file__).resolve().parent
FIXTURES = TOOLS.parent / "tests/fault_campaign"
# suite, fixed hit count, trigger, decision, retained observation, metric
CASES = {
    "controller": (None, 1, "invalid, busy, maximum and spent plans", "reject or exhaust",
                   "256 hits after 65535 skipped visits, successful rearm", "plan_bytes"),
    "allocation": ("psram_allocator", 64, "allocator lock failure and oversized realloc",
                   "reject allocation", "live bytes preserved, usage returns to baseline", "allocator_peak_bytes"),
    "flash": ("config_transaction_reboot_recovery", 1, "first stage page fails",
              "do not activate", "source 1 after reboot", "media_bytes"),
    "corrupt": ("config_transaction_reboot_recovery", 1, "flip RUNNING payload byte",
                "select last known good", "source 1 restored, recovery OK", "media_bytes"),
    "timeout": ("channel_runtime", 1, "one read timeout on channel 3",
                "isolate BAD channel", "channel 0 GOOD, channel 3 GOOD on next poll", "active_channels"),
    "flap": ("w5x00_transport", 50, "two bad PHY reads",
             "down once per outage", "link restored, mutex released", "consecutive_failed_reads"),
    "stage": ("config_transaction_backend", 771, "cut each stage page at every byte boundary",
              "never activate staging", "old running payload, exact stage commit only", "media_bytes"),
    "promotion": ("config_transaction_backend", 1542, "cut each promotion page at every byte boundary",
                  "accept only committed payload", "exact old or new profile bytes", "media_bytes"),
    "reset": ("maintenance_journal_backend", 257, "cut maintenance epoch reset commit",
              "switch epoch only on exact commit", "retry is idempotent and preserves revision", "media_bytes"),
    "journal": ("maintenance_journal_backend", 1028, "cut each append page at every byte boundary",
                "retain proven snapshot", "next append survives second reboot", "media_bytes"),
    "metadata": ("ota_state_v2", 4096, "truncate successor sector",
                 "reject incomplete commit", "old generation until complete sector", "sector_buffers_bytes"),
    "signed": ("ota_verifier", 96, "interrupt signed state and bank writes",
               "boot only verified image", "old image unless new confirmation fully committed, matching floor", "media_bytes"),
}
REGRESSIONS = ("v061_authorization", "supervision_service", "runtime_recovery",
               "bootloader_recovery", "watchdog_recovery", "ota_flash_copy",
               "ota_restore_recovery", "maintenance_service_atomic", "firmware_update_service_t3")


def run(command):
    result = subprocess.run(command, capture_output=True, text=True, timeout=180)
    if result.returncode:
        raise RuntimeError(f"{command} failed\n{result.stdout[-3000:]}\n{result.stderr[-3000:]}")
    return result.stdout


def negative_checks():
    with tempfile.TemporaryDirectory() as work:
        path = Path(work)
        result = subprocess.run(["gcc", "-DPICO_ON_DEVICE=1", "-fsyntax-only",
                                 str(FIXTURES / "controller.c")], capture_output=True, timeout=30)
        if result.returncode == 0 or b"T6 requires a native host" not in result.stderr:
            raise RuntimeError("device compilation guard was not exercised")
        fake = path / "contaminated.elf"
        fake.write_bytes(b"\x7fELF" + bytes(65530) + b"RP2_T6_HOST_ONLY")
        try:
            check(fake, "nm")
        except ValueError as error:
            if "host fault evidence" not in str(error):
                raise
        else:
            raise RuntimeError("marker accepted across a block boundary")
        if sys.platform.startswith("linux"):
            source = path / "fixture.c"
            source.write_text("int t6_fault_hit(void){return 0;} int main(void){return 0;}")
            run(["gcc", str(source), "-o", str(fake)])
            try:
                check(fake, "nm")
            except ValueError as error:
                if "links host controls" not in str(error):
                    raise
            else:
                raise RuntimeError("host symbols accepted")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--controller", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    negative_checks()
    rows = {}
    for suite in dict.fromkeys([case[0] for case in CASES.values()] + list(REGRESSIONS)):
        command = [str(args.controller.resolve())] if not suite else [
            sys.executable, str(TOOLS / f"test_{suite}.py")]
        if suite == "ota_verifier":
            command.append("--power-cuts")
        expected = {key for key, case in CASES.items() if case[0] == suite}
        for line in run(command).splitlines():
            if not line.startswith("RP2_T6_HOST_ONLY "):
                continue
            _, key, count, value, rss = line.split()
            if key not in expected:
                raise ValueError(f"duplicate or unexpected evidence {key}")
            expected.remove(key)
            _, total, trigger, decision, retained, unit = CASES[key]
            if (int(count) != total or int(value) <= 0 or int(rss) < 0 or
                    (sys.platform in ("win32", "linux") and int(rss) == 0)):
                raise ValueError(f"invalid evidence {line}")
            rows[key] = dict(trigger=trigger, expected=decision, observed=retained,
                             cases=total, fixture_peak_rss_bytes=int(rss) or None,
                             resources={unit: int(value)})
        if expected:
            raise ValueError(f"missing evidence {expected}")
        print(f"PASS {suite or 'controller'}", flush=True)
    report = dict(scope="host simulation", hardware=None, cases=rows, regressions=REGRESSIONS)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
