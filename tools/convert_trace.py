#!/usr/bin/env python3
"""Convert Alibaba cluster-trace-v2018 batch_task rows into a ksim trace CSV.

See tools/README.md for the source, terms of use, and the field mapping. Standard library only.

    python3 tools/convert_trace.py --input batch_task.tar.gz --out trace.csv --limit 5000
"""

import argparse
import csv
import heapq
import io
import sys
import tarfile

HEADER = "arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity"
DEFAULT_MACHINE_MEM_MIB = 384 * 1024  # assumption: plan_mem is a percentage of a 384 GiB machine


def map_row(row, machine_mem_mib=DEFAULT_MACHINE_MEM_MIB):
    """Map one batch_task row to (arrival_s, duration_ms, cpu_m, mem_mib, instances), or None.

    Columns: task_name, instance_num, job_name, task_type, status, start_time, end_time,
    plan_cpu (100 = 1 core), plan_mem (normalized 0..100). Only finished tasks with a positive
    duration and valid requests are kept.

    >>> map_row(["M1", "3", "j_1", "1", "Terminated", "100", "160", "50", "0.5"])
    (100, 60000, 500, 1966, 3)
    >>> map_row(["M1", "1", "j_1", "1", "Failed", "100", "160", "50", "0.5"]) is None
    True
    >>> map_row(["M1", "1", "j_1", "1", "Terminated", "100", "100", "50", "0.5"]) is None
    True
    >>> map_row(["M1", "1", "j_1", "1", "Terminated", "100", "160", "", "0.5"]) is None
    True
    >>> map_row(["M1", "1", "j_1", "1", "Terminated", "100", "160", "50", "101"]) is None
    True
    >>> map_row(["M1", "2", "j_1", "1", "Terminated", "7", "8", "100", "1"], machine_mem_mib=102400)
    (7, 1000, 1000, 1024, 2)
    """
    if len(row) != 9 or row[4] != "Terminated":
        return None
    try:
        instances = int(row[1])
        start, end = int(row[5]), int(row[6])
        plan_cpu, plan_mem = float(row[7]), float(row[8])
    except ValueError:
        return None
    # The trace marks invalid normalized values as -1 or 101.
    if instances <= 0 or end <= start or not (0 < plan_cpu) or not (0 < plan_mem <= 100):
        return None
    cpu_m = round(plan_cpu * 10)  # 100 = 1 core = 1000 millicores
    mem_mib = round(plan_mem / 100 * machine_mem_mib)
    if cpu_m <= 0 or mem_mib <= 0:
        return None
    return start, (end - start) * 1000, cpu_m, mem_mib, instances


def read_rows(path):
    """Yield CSV rows from batch_task.csv, or from batch_task.csv inside a .tar.gz."""
    if path.endswith((".tar.gz", ".tgz")):
        with tarfile.open(path, "r:gz") as tar:
            for member in tar:
                if member.isfile() and member.name.endswith(".csv"):
                    with tar.extractfile(member) as raw:
                        yield from csv.reader(io.TextIOWrapper(raw, encoding="utf-8", newline=""))
    else:
        with open(path, encoding="utf-8", newline="") as f:
            yield from csv.reader(f)


def pods(paths, machine_mem_mib):
    """One pod per task instance, all arriving when the task starts."""
    for path in paths:
        for row in read_rows(path):
            mapped = map_row(row, machine_mem_mib)
            if mapped is None:
                continue
            start, duration, cpu, mem, instances = mapped
            for _ in range(instances):
                yield start * 1000, duration, cpu, mem


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--input", nargs="+", required=True, help="batch_task.csv or batch_task.tar.gz")
    ap.add_argument("--out", required=True)
    ap.add_argument("--limit", type=int, help="keep only the N earliest pods")
    ap.add_argument("--machine-mem-mib", type=int, default=DEFAULT_MACHINE_MEM_MIB)
    args = ap.parse_args(argv)

    stream = pods(args.input, args.machine_mem_mib)
    # nsmallest keeps memory at O(limit) even over the full ~14M-row file.
    rows = heapq.nsmallest(args.limit, stream) if args.limit else sorted(stream)
    if not rows:
        sys.exit("no usable rows in input")
    origin = rows[0][0]  # rebase so the simulation starts at 0
    with open(args.out, "w", encoding="utf-8", newline="\n") as out:
        out.write(HEADER + "\n")
        for arrival, duration, cpu, mem in rows:
            out.write(f"{arrival - origin},{duration},{cpu},{mem},0,,,,\n")
    print(f"wrote {len(rows)} pods to {args.out}")


if __name__ == "__main__":
    main()
