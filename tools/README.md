# tools

Python helpers around `ksim`. Not needed to build or test the simulator.

## Real trace: Alibaba cluster-trace-v2018

**Choice.** `ksim` replays [Alibaba cluster-trace-v2018](https://github.com/alibaba/clusterdata/blob/master/cluster-trace-v2018/trace_2018.md),
table `batch_task`: about 4,000 machines over 8 days, 14.3 million task rows, each with a CPU
and memory request and start/end times. It downloads as one 125 MB archive. Google's
ClusterData 2019 was the alternative. It lives in BigQuery, and its 2011 release is about
40 GB, which is over this project's 2 GB budget.

**Source.** `http://aliopentrace.oss-cn-beijing.aliyuncs.com/v2018Traces/batch_task.tar.gz`
(the URL from the repository's `fetchData.sh`). The published SHA-256 is
`7c4b32361bd1ec2083647a8f52a6854a03bc125ca5c202652316c499fbf978c6`.

**Terms.** The repository README says: "You may use trace however you want as long as it is
for reseach or study purpose." It shows no formal license file. `examples/real-sample.csv`
is a small derived sample for study. The full trace is downloaded by you and never
committed.

**Field mapping** (`batch_task` columns: task_name, instance_num, job_name, task_type,
status, start_time, end_time, plan_cpu, plan_mem):

| ksim field | from | rule |
|---|---|---|
| rows kept | `status` | only `Terminated` tasks with `end_time > start_time` and valid requests |
| pods | `instance_num` | one pod per instance, all arriving when the task starts |
| `arrival_ms` | `start_time` (seconds) | × 1000, rebased so the first pod arrives at 0 |
| `duration_ms` | `end_time − start_time` | × 1000; every instance runs for the task's span |
| `cpu_m` | `plan_cpu` (100 = 1 core) | × 10 |
| `mem_mib` | `plan_mem` (normalized 0–100) | percent of an assumed 384 GiB machine (`--machine-mem-mib`). The trace keeps absolute memory confidential. Values −1 and 101 mean invalid and are skipped |
| `priority` | none | 0 for every pod: the trace has no priority field, so preemption never triggers on it |
| labels, selectors, tolerations, anti-affinity | none | empty |

**Usage.**

```bash
curl -O http://aliopentrace.oss-cn-beijing.aliyuncs.com/v2018Traces/batch_task.tar.gz
python3 tools/convert_trace.py --input batch_task.tar.gz --out examples/real-sample.csv --limit 20000
python3 -m doctest tools/convert_trace.py   # mapping tests; no output means pass
```

`--limit N` keeps the N earliest pods by arrival. Memory stays O(N) over the full file.

## Charts

```bash
pip install -r tools/requirements.txt
ksim run --cluster examples/cluster.json --trace examples/real-sample.csv --strategy examples/strategy-default.json --out results/kube-default
ksim run --cluster examples/cluster.json --trace examples/real-sample.csv --strategy examples/strategy-ffd.json --out results/ffd-batch
python3 tools/plot.py results/kube-default results/ffd-batch --out docs/img/
```

Each run folder becomes one line, named after the folder. The script writes
`utilization.png` (CPU allocated, %) and `pending.png` (pods waiting) and takes at most 4
runs per chart.

`plot_scaling.py` charts the CSV of the throughput benchmark: `ksim_throughput > results/throughput.csv`, then
`python3 tools/plot_scaling.py results/throughput.csv --out docs/img/scaling.png`.

## Real clusters

Both scripts need docker, kind and kubectl, and create a throwaway cluster.

- `kind-demo.sh`: a cluster to watch with `ksim serve --kube-proxy`.
- `kind-schedule.sh`: runs `ksim schedule` on a cluster and checks where the pods went.
