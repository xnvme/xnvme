"""
Measure direct and mediated NVMe reads with 'xnvme perf-mediate'
================================================================

Runs every entry of xnvme.bench_mediate.runs xnvme.bench_mediate.repeat
times, the whole list once per repetition, with the 'xnvme' installed on the
target. An entry names its mode, clients, queue depth, read size, controllers
(the first nctrlrs of xnvme.bench_mediate.bdfs), pace and, where it differs
from the defaults, its CPUs. Client i runs on client_cpus[i], and in mediate
mode the server runs on server_cpu.

Each run's result goes to artifacts/bench_mediate.json with the entry's name
and the repetition; artifacts/bench_mediate.md gives the median, minimum and
maximum of each entry. The step fails when a run fails or reports an error,
after running the rest.

Retargetable: True
------------------
"""

import json
import logging as log
import statistics
from pathlib import Path

import yaml


def spread(values, fmt):
    return (
        f"{fmt(statistics.median(values))} ({fmt(min(values))} to {fmt(max(values))})"
    )


def summary(results, repeat):
    rows = [
        "| Run | Mode | Clients x depth | Controllers | Read | Pace | IOPS | ns per I/O |"
        " Completions per pass | Doorbells per I/O |",
        "|---|---|---|---|---|---|---|---|---|---|",
    ]
    for name in dict.fromkeys(r["name"] for r in results):
        runs = [r for r in results if r["name"] == name and "iops" in r]
        if not runs:
            rows.append(f"| {name} | failed | | | | | | | | |")
            continue
        r = runs[0]
        rows.append(
            f"| {name} | {r['mode']} | {r['nclients']} x {r['qdepth']} | {r['nctrlrs']} |"
            f" {r['iosize']} B | {r['pace_ns'] / 1000:g} us |"
            f" {spread([x['iops'] / 1e6 for x in runs], lambda v: f'{v:.2f}M')} |"
            f" {spread([x['ns_per_io'] for x in runs], lambda v: f'{v:.0f}')} |"
            f" {spread([x['cpl_per_pass'] for x in runs], lambda v: f'{v:.1f}')} |"
            f" {spread([x['db_per_io'] for x in runs], lambda v: f'{v:.2f}')} |"
        )
    rows.append("")
    rows.append(
        f"Median (minimum to maximum) of {repeat} runs each. ns per I/O is the"
        " server's time in mediate mode and the clients' in direct mode."
    )
    return "\n".join(rows) + "\n"


def command(entry, bdfs, server_cpu, client_cpus, runtime):
    cpus = entry.get("client_cpus", client_cpus)[: entry["nclients"]]
    if entry["mode"] == "mediate":
        cpus = [entry.get("server_cpu", server_cpu)] + cpus
    args = [
        "xnvme perf-mediate",
        entry["mode"],
        ",".join(bdfs[: entry["nctrlrs"]]),
        f"--cpulist {','.join(str(c) for c in cpus)}",
        f"--qdepth {entry['qdepth']}",
        f"--iosize {entry['iosize']}",
        f"--runtime {runtime}",
    ]
    if entry.get("pace_ns"):
        args.append(f"--pace-ns {entry['pace_ns']}")
    return " ".join(args)


def main(args, cijoe):
    bdfs = cijoe.getconf("xnvme.bench_mediate.bdfs")
    server_cpu = cijoe.getconf("xnvme.bench_mediate.server_cpu")
    client_cpus = cijoe.getconf("xnvme.bench_mediate.client_cpus")
    runtime = int(cijoe.getconf("xnvme.bench_mediate.runtime", 3))
    repeat = int(cijoe.getconf("xnvme.bench_mediate.repeat", 3))
    entries = cijoe.getconf("xnvme.bench_mediate.runs")
    artifacts = Path(cijoe.output_path) / "artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)

    results = []
    first_err = 0
    for rep in range(repeat):
        for entry in entries:
            cmd = command(entry, bdfs, server_cpu, client_cpus, runtime)
            err, state = cijoe.run(cmd)
            record = {"name": entry["name"], "repeat": rep}
            result = None
            if not err:
                result = yaml.safe_load(state.output()).get("xnvme_perf_mediate")
            if result is None or result.get("errors"):
                log.error(f"run({entry['name']}), repeat({rep}), err({err})")
                first_err = first_err or err or 1
            if result is not None:
                record.update(result)
            results.append(record)

    (artifacts / "bench_mediate.json").write_text(json.dumps(results, indent=1) + "\n")
    (artifacts / "bench_mediate.md").write_text(summary(results, repeat))

    return first_err
