"""Run independent simulated boots with a mutex-backed FreeRTOS test port."""
from pathlib import Path
import subprocess
import tempfile


def check_workers(root: Path) -> None:
    """Keep the seven report sites downstream of their work, including idle passes."""
    services = root / "services/src"
    for file, task, work, slot in (
        ("network_manager", "network_manager_task", "network_manager_update_status();", "NETWORK"),
        ("sensor_manager", "sensor_manager_task", "channel_manager_poll_all(", "ACQUISITION"),
        ("sensor_manager", "sensor_manager_task", "sensor_manager_record_channel_history();", "HISTORY"),
        ("time_service", "time_service_task", "time_service_refresh();", "TIME"),
        ("alarm_service", "alarm_service_task", "alarm_service_evaluate_all(", "ALARM"),
        ("audit_journal_service", "audit_journal_service_task", "audit_journal_service_process();", "STORAGE"),
    ):
        source = (services / f"{file}.c").read_text(encoding="utf-8")
        begin = source.index(f"void {task}(void *argument)")
        body = source[begin:source.index("\n}", begin)]
        if body.index(work) >= body.index(f"supervision_report(SUPERVISION_{slot},"):
            raise AssertionError(f"{task} reports {slot} before completing work")
    lifecycle = (root / "opcua_model/src/model_core_lifecycle.c").read_text(encoding="utf-8")
    iterate = lifecycle.index("UA_UInt16 wait_ms = UA_Server_run_iterate(server, false);")
    ready = lifecycle.index("ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA", iterate)
    if ("supervision_report(SUPERVISION_OPCUA, degraded)" not in lifecycle[iterate:ready]
            or "g_model_pubsub.failed" not in lifecycle[iterate:ready]):
        raise AssertionError("missing completed server iteration report")
    shutdown = lifecycle.index("status = UA_Server_run_shutdown(server);", ready)
    if "supervision_begin_opcua_restart()" not in lifecycle[ready:shutdown]:
        raise AssertionError("missing controlled restart budget")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    check_workers(root)
    tests = root / "static/tests/supervision_service"
    with tempfile.TemporaryDirectory(prefix="supervision-") as directory:
        exe = Path(directory) / "supervision_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
            f"-I{tests}", f"-I{root / 'services/include'}",
            str(root / "services/src/supervision_service.c"),
            str(tests / "supervision_service_test.c"), "-o", str(exe),
        ], check=True, timeout=60)
        for case in ("missing", "late", "runtime", "poll", "threads"):
            subprocess.run([str(exe), case], check=True, timeout=20)
            print(f"supervision {case}: PASS")

        app = (root / "app/basic_profile/main.c").read_text(encoding="utf-8")
        start = app.index("static void watchdog_task(void *argument)")
        end = app.index("\n}", app.index("static void app_start_watchdog_task(void)", start))
        (Path(directory) / "watchdog_task.inc").write_text(app[start:end+2], encoding="utf-8")
        for diagnostic in (False, True):
            subprocess.run([
                "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                *(["-DW5X00_DIAGNOSTIC_NO_OPCUA"] if diagnostic else []),
                f"-I{directory}", f"-I{tests}", f"-I{root / 'services/include'}",
                str(root / "services/src/supervision_service.c"),
                str(tests / "runtime_test.c"), "-o", str(exe),
            ], check=True, timeout=60)
            cases = ["diagnostic"] if diagnostic else [
                "ota", "veto", "startup", "restart", *map(str, range(7))]
            for case in cases:
                subprocess.run([str(exe), case], check=True, timeout=10)
                print(f"watchdog {case}: PASS")


if __name__ == "__main__":
    main()
