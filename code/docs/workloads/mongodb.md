# MongoDB workload

MongoDB is the second non-MySQL XOBO workload. Record the exact `mongod` and
YCSB versions in experiment metadata. Use the same native non-PIE server
binary for BASE and XOBO.

## Dataset preparation

```bash
export MONGO_BIN=/absolute/path/to/mongodb/bin
export MONGO_DATA=/absolute/path/to/mongodb-data
export YCSB=/absolute/path/to/ycsb/bin/ycsb
export YCSB_WORKLOAD=/absolute/path/to/ycsb/workloads/workloada

mkdir -p "$MONGO_DATA"
"$MONGO_BIN/mongod" --version
"$MONGO_BIN/mongod" --dbpath "$MONGO_DATA" --port 27018 \
  --bind_ip 127.0.0.1 --nounixsocket

"$YCSB" load mongodb -P "$YCSB_WORKLOAD" \
  -p mongodb.url=mongodb://127.0.0.1:27018/ycsb \
  -threads 16
```

Stop the preparation server cleanly. Edit `config/mongodb.json` or copy
`configs/workloads/mongodb.json.example` to a machine-local JSON file and
replace every `<...>` value. Use a dedicated `xobo_data/mongodb/` artifact
directory.

## Static extraction, fresh profile, and A/B

```bash
export XOBO_CONFIG=/absolute/path/to/mongodb.json
cd /absolute/path/to/xobo-master

./build/bin/ExtractCallSites
./build/bin/ExtractIndirectCallSites
./build/bin/Tracer

python3 scripts/run_workload_experiment.py \
  --config "$XOBO_CONFIG" --mode base --run 1 --check-only
python3 scripts/run_workload_experiment.py \
  --config "$XOBO_CONFIG" --mode xobo --run 1 --check-only
```

The fresh profile is accepted only if indirect LBR data, moved-function maps,
and indirect-site tables are non-empty. Remove `--check-only` after validation
and execute `BASE1 -> XOBO1 -> BASE2 -> XOBO2 -> BASE3 -> XOBO3`.

YCSB reports latency in microseconds; `scripts/analyze_workloads.py` converts
it to milliseconds. When several operation classes exist, average latency is
operation-count weighted and P95/P99 use the worst reported operation class.
