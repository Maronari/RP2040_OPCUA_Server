"""Synthetic threshold tests. These rows are never release measurements."""
import benchmark_profiles
from orchestrate_benchmark_capture import compare_tcp


def fixture(clients, repeat, case):
    active = case not in ("off", "idle")
    return dict(clients=clients, repeat=repeat, case=case, readsMs=[10]*1000,
                network={"mode": "static"}, build="tcp-off" if case == "off" else "tcp-on",
                security="Basic256Sha256/SignAndEncrypt",
                mqtt=clients == 4, maximumExport=clients == 4, durationS=600, warmupS=60,
                coldSetupMs=5000, warmSetupMs=100, watchdogProgress=10, watchdogResets=0,
                lwipFailures=0, leakedConnections=0, lostSessions=0, missedPublishes=0, allocationFailures=0,
                heapMin=32768, largestBlockMin=16384, sensorStack=512, tcpipStack=512, networkStack=512,
                opcuaStack=4096, devices=2 if active else 0, groups=8 if active else 0, periodMs=2000,
                grantGapMs=20, sensorPassUs=250, retries=10, initialSweepMs=2200, healthyGapMs=3400,
                cycles=[dict(freshSampleMs=2200, freshSessions=clients, phyMs=10, dhcpMs=20)]*10,
                coreCallbackUs=250, closeMs=40, deadlineMissesHealthy=0, healthyReplyMs=100,
                psramPeak=100000)


def main():
    rows = [fixture(*key) for key in benchmark_profiles.tcp_matrix()]
    assert len(compare_tcp({"runs": rows})) == 42
    for field, value in (("readsMs", [18]*1000), ("sensorStack", None), ("retries", 0),
                         ("lostSessions", 1), ("healthyGapMs", 3401), ("psramPeak", 108193),
                         ("lwipFailures", 1), ("grantGapMs", 21), ("watchdogProgress", 0),
                         ("coreCallbackUs", 251), ("closeMs", 41), ("deadlineMissesHealthy", 1),
                         ("healthyReplyMs", 101), ("build", "tcp-off"), ("repeat", True),
                         ("durationS", 700), ("case", "active")):
        original = rows[3][field]
        rows[3][field] = value
        try:
            compare_tcp({"runs": rows})
        except ValueError:
            pass
        else:
            raise AssertionError(field)
        rows[3][field] = original
    rows[0]["build"] = "tcp-on"
    try:
        compare_tcp({"runs": rows})
    except ValueError:
        pass
    else:
        raise AssertionError("same image passed as TCP enabled and disabled")
    print("TCP benchmark matrix and rejection fixtures PASS")


if __name__ == "__main__":
    main()
