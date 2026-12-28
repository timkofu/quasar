"""What Quasar finds out about the machine, checked against the kernel."""

import os
from pathlib import Path

from quasar import _quasar


def _cpu_flags():
    for line in Path("/proc/cpuinfo").read_text().splitlines():
        if line.startswith("flags"):
            return set(line.partition(":")[2].split())
    raise AssertionError("/proc/cpuinfo lists no flags")


def test_vector_extensions_match_the_kernels():
    flags = _cpu_flags()
    found = _quasar.hardware()
    assert found["avx"] == ("avx" in flags)
    assert found["avx2"] == ("avx2" in flags)
    assert found["avx512"] == (
        {"avx512f", "avx512bw", "avx512cd", "avx512dq", "avx512vl"} <= flags
    )


def test_sizes_match_the_operating_systems():
    found = _quasar.hardware()
    bytes_of_ram = os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    # A virtual machine's balloon can move it between the two reads.
    assert abs(found["memory"] - bytes_of_ram) <= bytes_of_ram // 20
    assert 0 < found["memory_limit"] <= found["memory"]
    assert 1 <= found["cpus"] <= len(os.sched_getaffinity(0))
    assert found["l1d"] > 0 and found["l2"] > 0
