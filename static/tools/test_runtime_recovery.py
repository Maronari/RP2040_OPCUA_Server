"""Exercise production recovery paths with simulated time, transport and clients."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    network = (ROOT / "services/src/network_manager.c").read_text(encoding="utf-8")
    lifecycle = (ROOT / "opcua_model/src/model_core_lifecycle.c").read_text(encoding="utf-8")
    ua = (ROOT / "port/open62541/open62541.c").read_text(encoding="utf-8")

    def function(source, signature):
        start = source.index(signature)
        return source[start:source.index("\n}", start) + 2] + "\n"

    with tempfile.TemporaryDirectory(prefix="recovery-") as directory:
        path = Path(directory)
        (path / "network.inc").write_text(
            network[network.index("static w5x00_ethernet_driver_t g_driver"):
                    network.index("bool network_manager_init(")] +
            function(network, "static void network_manager_recover("), encoding="utf-8")
        (path / "mqtt.inc").write_text(
            function(lifecycle, "static void model_poll_mqtt(") +
            function(lifecycle, "static bool model_prepare_optional_buffers("), encoding="utf-8")
        (path / "topics.inc").write_text(
            function(ua, "static void\nremoveTopicConnection(") +
            function(ua, "static void\nremoveTopicConnectionDelayed(") +
            function(ua, "static void\nMQTTKeepAliveCallback("), encoding="utf-8")
        admission = ua[ua.index("    if(scs->currentChannelCount >= config->maxSecureChannels"):
                       ua.index("    /* Allocate memory for the SecureChannel */",
                                ua.index("    if(scs->currentChannelCount >= config->maxSecureChannels"))]
        (path / "admission.inc").write_text(
            function(ua, "static UA_Boolean\npurgeFirstChannelWithoutSession(") +
            "static int admit(UA_BinaryProtocolManager *bpm) {\n"
            "    counters *scs = &bpm->statistics, *config = &bpm->limits;\n" +
            admission + "    ++scs->currentChannelCount; return 0;\n}\n", encoding="utf-8")
        for required in ("config->maxSessions = 4;", "config->maxSecureChannels = 4;",
                         "config->maxPublishReqPerSession = 4;", "config->maxSubscriptions = 4;"):
            if required not in lifecycle:
                raise AssertionError(required)
        exe = path / "recovery.exe"
        subprocess.run([args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        *(["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
                          if args.sanitize else []),
                        f"-I{path}", f"-I{ROOT / 'services/include'}",
                        f"-I{ROOT / 'static/tests/w5x00_transport'}",
                        str(ROOT / "static/tests/runtime_recovery/runtime.c"), "-o", str(exe)],
                       check=True, timeout=60)
        subprocess.run([str(exe)], check=True, timeout=15, stdout=subprocess.DEVNULL)
    print("Network, MQTT, optional PSRAM and channel admission recovery: PASS")


if __name__ == "__main__":
    main()
