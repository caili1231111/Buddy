# Buddy FTL Artifact for FEMU
This repository contains a FEMU-based SSD emulator artifact for evaluating
superblock-management mechanisms in the BBSSD FTL. The implementation extends
FEMU with multiple allocation and garbage-collection policies, including
large-only, small-only, plan, plan+, copyback, and buddy-expansion.

This codebase is built on top of FEMU. The original FEMU README is preserved in
[README_FEMU.md](README_FEMU.md), and the upstream QEMU README is preserved in
[README.rst](README.rst).

## Implemented Mechanisms

The BBSSD FTL includes the following mechanisms:

- `baseline_large`: allocate writes using large superblocks.
- `baseline_small`: allocate writes using small superblocks.
- `plan`: mixed large/small allocation policy.
- `plan_plus_1pct`: plan+ with 1% reserved large-block threshold.
- `plan_plus_5pct`: plan+ with 5% reserved large-block threshold.
- `supercopyback`: super-copyback support for packing partial 4 KB pages.
- `buddy_expansion`: buddy allocation with idle expansion GC.

## Important Files

```text
hw/femu/bbssd/ftl.c                 FTL implementation
hw/femu/bbssd/ftl.h                 FTL data structures and parameters
build-femu/run_fio.sh               One-command FIO reproduction wrapper
build-femu/fio_latency_mixed_guest.sh Guest-side FIO experiment driver
README_FEMU.md                      Original FEMU README
README.rst                          Original QEMU README
```

## Build and Run FEMU

Follow the original FEMU setup instructions in [README_FEMU.md](README_FEMU.md)
to build FEMU and boot the guest VM in the bb mode. 

```bash
./femu-compile.sh
./run-blackbox.sh
```

The FIO reproduction below assumes that the
FEMU guest is reachable from the host through SSH on port `8080`:

```bash
ssh -p 8080 femu@localhost
```

It also assumes that the guest NVMe SSD is exposed as:

```text
/dev/nvme0n1
```

## FIO Experiment Reproduction

The main reproducible experiment uses `fio-3.36` inside the FEMU guest and runs
directly on `/dev/nvme0n1`. The script resets the SSD before each test case, so
do not run it on a device that contains important data.

### 1. Check the Guest Environment

Inside the FEMU guest:

```bash
lsblk
fio --version
```

Expected FIO version:

```text
fio-3.36
```

The reported experiment used the following guest environment:

```text
Guest OS: Ubuntu 20.04.6 LTS
Guest kernel: 6.10.0-rc4+
fio version: fio-3.36
Device: /dev/nvme0n1
Controller: /dev/nvme0
```

### 2. Copy Scripts to the Guest

From the host:

```bash
scp -P 8080 build-femu/fio_latency_mixed_guest.sh build-femu/run_fio.sh femu@localhost:~
ssh -p 8080 femu@localhost 'chmod +x ~/fio_latency_mixed_guest.sh ~/run_fio.sh'
```

### 3. Run the Experiment

Inside the guest:

```bash
~/run_fio.sh
```

No arguments are required. By default, `run_fio.sh` runs all mechanisms except
standalone `buddy`:

```text
baseline_large
baseline_small
plan
plan_plus_1pct
plan_plus_5pct
supercopyback
buddy_expansion
```

The default workloads are:

```text
rand100 rand90 rand80 rand70 rand60 rand50 rand40 rand30 rand20 rand10
```

Here, `randXX` means a random mixed read/write workload with `XX%` writes.

### 4. Output Files

The default output directory is:

```bash
~/femu-results/L3M3S4_rand100_to10_buddy_expansion
```

Important output files:

```text
run_config.txt          Full configuration of the run
latency_summary.csv     Parsed latency summary
*_mixed.json            Raw FIO JSON result for each test case
*_pre_fill.log          Raw prefill log
*_pre_small_fill.log    4 KB partial-write preconditioning log
*_pre_invalidate.log    Random invalidation log
```

### 5. Print Average Latency

```bash
python3 - <<'PY'
import csv, os

p = os.path.expanduser("~/femu-results/L3M3S4_rand100_to10_buddy_expansion/latency_summary.csv")
mechs = [
    "baseline_large", "baseline_small", "plan", "plan_plus_1pct",
    "plan_plus_5pct", "copyback", "buddy_expansion",
]
workloads = [f"rand{i}" for i in range(10, 101, 10)]

rows = []
with open(p, newline="") as f:
    for r in csv.DictReader(f):
        if r["op"] == "total":
            rows.append(r)

vals = {(r["workload"], r["mechanism"]): float(r["lat_mean_us"]) / 1000.0 for r in rows}

print("Average total IO latency (ms)")
print(f"{'workload':<10}" + "".join(f"{m:>18}" for m in mechs))
for w in workloads:
    print(f"{w:<10}" + "".join(f"{vals.get((w, m), float('nan')):>18.3f}" for m in mechs))
PY
```

## Notes

- The experiment is destructive to `/dev/nvme0n1` inside the guest.
- The wrapper script can still be customized through environment variables. For
  example, to use a different output directory:

```bash
OUT_ROOT=~/my-results RUN_ID=my-run ~/run_fio.sh
```

## Acknowledgments

This artifact is based on FEMU, a fast, accurate, scalable, and extensible NVMe
SSD emulator built on QEMU/KVM. Please refer to [README_FEMU.md](README_FEMU.md)
for the original FEMU documentation and citation information.
