"""Exercise the real sensor loop, registry, catalog and RTU driver on a virtual bus."""
import argparse
import pathlib
import subprocess
import tempfile


def main(graph_oracle=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(__file__).resolve().parents[2]
    off = ("ADC_VOLTAGE", "GPIO_INPUT", "GPIO_OUTPUT", "ADS8688", "AD5422",
           "MAX22190", "IPS2050", "UIC", "SYNTHETIC")
    with tempfile.TemporaryDirectory(prefix="rtu-schedule-") as directory:
        exe = pathlib.Path(directory) / "schedule.exe"
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
        common = [
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *flags,
            *(f"-DFIRMWARE_ENABLE_NATIVE_{name}_DRIVER=0" for name in off),
            "-Istatic/tests/sensor_manager", "-Iservices/include", "-Iservices/src",
            "-Idrivers/include", "-Iport/psram",
            "services/src/channel_manager.c", "services/src/sensor_manager.c",
            "services/src/driver_catalog.c", "drivers/src/modbus_registers.c",
        ]
        rtu = ["-DFIRMWARE_ENABLE_MODBUS_RTU=1", "drivers/src/uart_transport.c",
               "drivers/src/modbus_rtu.c", "drivers/src/modbus_rtu_channel_driver.c"]
        transaction = [
            "-UFIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER", "-DFIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER=1",
            "-Istatic/tests/config_transaction", "-Iota/include", "-Iota/src",
            '-DCONFIG_RTU_HW_REVISION="rp2350_industrial_mvp_v1/W5500"',
            "drivers/src/config_transaction_backend.c", "ota/src/ota_state.c",
            *(f"services/src/config_{unit}.c" for unit in
              ("service", "compat", "store_service", "validate_service", "export_service", "import_service")),
            "static/tests/config_transaction/rtu_transaction_test.c",
        ]
        if args.cc == "gcc":
            transaction.extend(["-Og", "-Wno-format-truncation"])
        schedule = [
            "-Istatic/tests/board_diagnostics_service", "-Iota/include",
            "-Iport/FreeRTOS-Kernel/inc/ua_port_alloc",
            "services/src/alarm_service.c", "services/src/device_health_service.c",
            "static/tests/modbus_rtu/schedule_test.c",
        ]
        tcp_sources = ["-DFIRMWARE_ENABLE_MODBUS_TCP=1", "-Iport/lwip",
                       "drivers/src/modbus_tcp.c", "drivers/src/modbus_tcp_channel_driver.c"]
        tcp = [*schedule[:-1], *tcp_sources, "static/tests/modbus_tcp/schedule_test.c"]
        if graph_oracle is not None:
            # Keep the existing scheduler spies, forwarding derived samples to the actual ring.
            adapter = (root / "opcua_model/src/model_pubsub.c").read_text(encoding="utf-8")
            start = adapter.index("UA_StatusCode model_pubsub_add_telemetry_writer_for_channel(")
            end = adapter.index("\n}", start) + 2
            (pathlib.Path(directory) / "pubsub_adapter.inc").write_text(adapter[start:end], encoding="utf-8")
            # Interpose only the graph compiler's identity call for the collision test.
            compiler = pathlib.Path(directory) / "graph.c"
            compiler.write_text('#define config_service_computed_identity test_source_identity\n'
                                '#include "computed_graph.c"\n', encoding="utf-8")
            history = pathlib.Path(directory) / "history.o"
            subprocess.run([args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                            "-fshort-enums", "-Istatic/tests/history_service", "-Iservices/include",
                            "-Idrivers/include", "-Iport/psram",
                            "-Dhistory_service_record_channel_sample=ring_record",
                            "-Dhistory_service_poll=ring_poll", "-Dhistory_service_clear_channel=ring_clear",
                            "-c", "services/src/history_service.c", "-o", str(history)],
                           cwd=root, check=True, timeout=30)
            subprocess.run([*common, *rtu, *transaction, *tcp_sources, str(history),
                            f"-I{directory}", "static/tests/computed/pubsub_test.c",
                            "-DFIRMWARE_ENABLE_COMPUTED_CHANNELS=1", "-fshort-enums", "-ffp-contract=off",
                            "drivers/src/computed_channel.c", "drivers/src/computed_driver.c", str(compiler), "services/src/computed_runtime.c", "services/src/computed_profile.c",
                            "static/tests/computed/computed_graph_test.c", "-o", str(exe)],
                           cwd=root, check=True, timeout=90)
            subprocess.run([str(exe)], input=graph_oracle, check=True, timeout=90)
            # The same services without either adapter.
            only = [s.replace("config_transaction/rtu_transaction_test.c", "computed/computed_only_test.c")
                    .replace("DRIVER=1", "DRIVER=0") for s in transaction]
            common.remove("drivers/src/modbus_registers.c")
            subprocess.run([*common, *only, "-DFIRMWARE_ENABLE_COMPUTED_CHANNELS=1", "-fshort-enums",
                            "-ffp-contract=off", "drivers/src/computed_channel.c", "drivers/src/computed_driver.c",
                            *(f"services/src/computed_{unit}.c" for unit in ("graph", "runtime", "profile")),
                            "-o", str(exe)], cwd=root, check=True, timeout=90)
            subprocess.run([str(exe)], check=True, timeout=30)
            return
        tcp_only = [s.replace("config_transaction/rtu_transaction_test.c", "modbus_tcp/tcp_only_test.c").replace("DRIVER=1", "DRIVER=0")
                    for s in transaction]
        for sources in ([*rtu, *schedule], [*rtu, *tcp], [*rtu, *transaction],
                        [*rtu, *transaction, *tcp_sources],
                        ["-DFIRMWARE_ENABLE_MODBUS_RTU=0", *tcp_only, *tcp_sources]):
            subprocess.run([*common, *sources, "-o", str(exe)], cwd=root, check=True)
            subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
