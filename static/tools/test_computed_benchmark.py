"""Synthetic admission vectors only. No board measurements."""
from orchestrate_benchmark_capture import COMPUTED_CASES, compare_computed


def fixture(case):
    outputs, depth, window, failed = {
        "off": (0, 0, 0, 0),
        "idle": (0, 0, 0, 0),
        "single": (1, 1, 0, 0),
        "chain": (8, 8, 0, 0),
        "fanout": (8, 1, 0, 0),
        "rms": (4, 1, 128, 0),
        "mixed-fault": (1, 1, 0, 1),
    }[case]
    active = case not in ("off", "idle")
    return dict(case=case, runId=case, build="disabled" if case == "off" else "enabled",
                outputs=outputs, depth=depth, windowSamples=window, failedPeers=failed,
                board="fixture", clockHz=150000000, compiler="fixture", options="base",
                clients=1, security="Basic256Sha256/SignAndEncrypt", traffic="fixture",
                periodsMs=[100, 2000], durationS=600, warmupS=60, network="static",
                heapMin=32768, largestBlockMin=16384, sensorStack=512, alarmStack=512,
                opcuaStack=16384, networkProgress=1, captureUs=75, arithmeticUs=300, commitUs=125,
                passUs=500 if active else 0, criticalUs=25, qualityUs=40, sourceAgeMs=100,
                missedDeadlines=0, watchdogResets=0, readsMs=[10]*1000, psramBytes=8388608,
                psramFreeMin=524288, psramLargestMin=262144, psramPeak=1000000,
                graphBytes=18432 if active else 0)


if __name__ == "__main__":
    rows = [fixture(case) for case in COMPUTED_CASES]
    assert len(compare_computed(rows)) == 7
    bad = [rows[:-1], rows[:-1] + rows[:1]]
    for case in ("chain", "rms", "mixed-fault"):
        bad.append([dict(fixture("single"), case=case, runId=case) if row["case"] == case else row
                    for row in rows])
    for field in ("outputs", "depth", "windowSamples", "failedPeers"):
        for value in (False, 0.0, None):
            bad.append([dict(rows[0], **{field: value})] + rows[1:])
    for key, value in (("board", "other"), ("runId", "off"), ("build", "disabled"),
                       ("captureUs", 76), ("commitUs", None), ("sourceAgeMs", float("nan")),
                       ("networkProgress", 0), ("psramPeak", 1018433), ("missedDeadlines", 1),
                       ("sensorStack", 511), ("readsMs", [18]*1000)):
        bad.append(rows[:-1] + [dict(rows[-1], **{key: value})])
    for invalid in bad:
        try:
            compare_computed(invalid)
        except ValueError:
            continue
        raise AssertionError("invalid computed capture accepted")
    print("Computed capture validation: PASS")
