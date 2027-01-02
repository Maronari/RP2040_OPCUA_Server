"""Cross-check the C compiler against all four-node binary dependency graphs."""
from graphlib import CycleError, TopologicalSorter
from itertools import product

import test_modbus_schedule


def oracle():
    # 0..3 are computed and 4 is the single physical source.
    results = bytearray()
    for edges in product(range(5), repeat=8):
        graph = {i: set(edges[2*i:2*i+2]) - {4} for i in range(4)}
        try:
            TopologicalSorter(graph).prepare()
        except CycleError:
            results.append(ord("0"))
        else:
            results.append(ord("1"))
    if len(results) != 390625 or results.count(b"1") != 5941:
        raise RuntimeError("unexpected T0 graph oracle counts")
    return results


if __name__ == "__main__":
    test_modbus_schedule.main(oracle())
