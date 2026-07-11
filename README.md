# Multicore Programming Final Project - DORADD Optimization

This repository contains the optimization project for the **DORADD** high-performance deterministic parallel runtime.

---

## Repository Structure

- [doradd/](): The main DORADD project repository, including source files and benchmark workloads (YCSB and TPCC-NP).
- [prod/](): Production Docker files and scripts to build, test, and run the project inside an isolated environment.
- [running_on_server/](): Java runner script (`MppRunner.java`) to execute commands on the remote multicore server.

---

## Building the Docker Image

We provide convenient, cross-platform build scripts inside the `prod/` folder to build the Docker image. The scripts automatically use the root of this workspace as the build context, and utilize the `.dockerignore` file to optimize compilation speed (ignoring massive pre-generated log files and local build folders).

### Option A: Using Windows Batch Script (CMD/PowerShell)
From the root of the workspace, run:
```batch
.\prod\build_image_for_prod.bat <version_tag>
```
*Example:*
```batch
.\prod\build_image_for_prod.bat build_test_1
```

### Option B: Using PowerShell Script
From the root of the workspace, run:
```powershell
.\prod\build_image_for_prod.ps1 <version_tag>
```

### Option C: Using Linux Shell Script
From the root of the workspace, run:
```bash
./prod/build_image_for_prod.sh <version_tag>
```

### Option D: Manual Docker Command
If you prefer building manually, run the following command from the workspace root:
```bash
docker build --pull -f prod/dockerfile -t doocksxi95/multicore_prog_fp:<version_tag> .
```

---

## Pushing the Docker Image to Docker Hub

To push the compiled image to your registry (the scripts use `doocksxi95/multicore_prog_fp` by default):

1. **Log in to Docker Hub** (if not already logged in):
   ```bash
   docker login
   ```
2. **Push the specific tag**:
   ```bash
   docker push doocksxi95/multicore_prog_fp:<version_tag>
   ```

*Note: You can uncomment the push lines at the end of the build scripts (`prod/build_image_for_prod.bat`, `prod/build_image_for_prod.sh`, or `prod/build_image_for_prod.ps1`) to automate pushing immediately after a successful build.*

---

## Pulling the Docker Image

To retrieve the built image from the Docker registry onto a different machine or server:
```bash
docker pull doocksxi95/multicore_prog_fp:<version_tag>
```

---

## Running Benchmarks Inside the Container

The production image starts [`prod/run_benchmark_and_print_results_to_console.sh`](prod/run_benchmark_and_print_results_to_console.sh) automatically when the container launches. That script now:

- detects the current machine limits through [`doradd/tools/recommend_run_config.py`](doradd/tools/recommend_run_config.py)
- builds the DORADD app inside the container
- generates the YCSB and TPCC input logs with the detected safe sizes
- runs the benchmarks that fit the environment
- prints each benchmark's latency log to stdout after it finishes

To manually run the container and print the benchmark results (YCSB and TPCC) to the console:
```bash
docker run --rm --privileged doocksxi95/multicore_prog_fp:<version_tag>
```

The deployment environment captures stdout, so the printed latency logs are preserved in the text file returned by the platform.

You can override the runtime behavior with environment variables:

- `REQUEST_ARRIVAL_PATTERN` and `NANO_SEC_INTERVAL` control the benchmark arrival model
- `CORE_CNT` controls the benchmark core count
- `CPU_SET` controls the CPU affinity passed to `taskset`
- `YCSB_BEFORE_CMD` and `YCSB_AFTER_CMD` run shell commands immediately before and after YCSB
- `TPCC_BEFORE_CMD` and `TPCC_AFTER_CMD` run shell commands immediately before and after TPCC

*Note: `--privileged` or appropriate capabilities may be required to run with `taskset` and CPU affinity settings inside the container.*

### Container Workflow Summary

When the container starts, the Dockerfile launches the shell workflow directly. That script handles setup, benchmark selection, and printing results, so the normal path is simply:

1. Build the Docker image.
2. Start the container.
3. Read the benchmark logs from the container stdout output.

---

## Executing on the Multicore Server

The multicore server executes workloads using a Java runner called `MppRunner`. 

1. Edit the command to execute inside `running_on_server/MppRunner.java`:
   ```java
   private static final String COMMAND = "docker run --rm --privileged doocksxi95/multicore_prog_fp:<version_tag>";
   ```
2. Compile and run the Java files from the `running_on_server/` directory:
   ```batch
   cd running_on_server
   build.bat
   ```
3. Place the compiled `.class` files in the server's shared directory as required. The server will run `MppRunner` and output results to `mpp.out`.


## Push the image to docker hub
```
docker push doocksxi95/multicore_prog_fp:<version_tag>
```


## Read-Read Optimization — Why Application-Level Changes Are Needed

The read-read concurrency optimization touches **two layers**: the Verona-RT runtime (`doradd/external/verona-rt/`) and the YCSB application (`doradd/app/ycsb.cc`). This section explains why changes to the application code are necessary.

### The problem: the baseline tells the runtime nothing

In the original DORADD baseline, every row is passed to `when()` as a plain writable cown:

```cpp
// Baseline — ALL 10 rows acquired as exclusive writers, even if 8 are only read
when(row0, row1, ..., row9) << [ws_cap](...) {
    // only INSIDE the lambda does write_set decide read vs write
    if (write_set & 0x1) memset(...);  // write
    else sum += ...;                    // read
};
```

The runtime sees 10 **write** requests and serializes everything. The `write_set` bitmask that distinguishes reads from writes is **only** consumed *inside* the lambda body (the `TXN` macro's `if` branch). The scheduler never sees it.

### What had to change

**Approach A** (`-DRR_READ_COALESCE`): the `write_set` is **lifted out** of the lambda body and passed to the runtime *before* scheduling via a new `apply_with_read_mask()` API:

```cpp
uint32_t read_mask = (~(uint32_t)ws_cap) & ((1u << ROWS_PER_TX) - 1u);
when(row0, ..., row9).apply_with_read_mask(read_mask, [ws_cap](...) { ... });
```

This marks each `Request` as `Request::read()` or `Request::write()` before the scheduler processes it.

**Approach C** (`-DRR_RW_LEASE`): a **whole-transaction branch** is added — if `ws_cap == 0` (all 10 rows are reads), the transaction uses `read()` wrappers; otherwise it falls back to the baseline exclusive `when()`:

```cpp
if (ws_cap == 0) {
    when(read(row0), read(row1), ..., read(row9)) << [](...) { /* checksum only */ };
} else {
    // baseline exclusive when()
}
```

### Two-layer separation

| Layer | What it knows | What it provides |
|---|---|---|
| **Runtime** (`behaviourcore.h`, `cown.h`) | Nothing about YCSB transactions | Read-aware scheduling protocol (reader chains, `ReadRefCount`, writer parking) |
| **Application** (`ycsb.cc`) | Which rows are reads vs. writes (from `write_set`) | Must **tell** the runtime via `Request::read()` / `apply_with_read_mask()` |

The runtime changes give the *ability* to schedule reads concurrently. The `ycsb.cc` changes are the only place that has the information to actually use that ability. The app declares intent; the runtime enforces the concurrency rules.

---

## doradd README additions


## Container Workflow

If you use the production Docker image from the parent repository, the container starts [`prod/run_benchmark_and_print_results_to_console.sh`](../prod/run_benchmark_and_print_results_to_console.sh) automatically.

That script:

- reads the current environment limits with [`doradd/tools/recommend_run_config.py`](../doradd/tools/recommend_run_config.py)
- builds the app inside the container
- generates the benchmark logs at safe sizes for the detected machine
- runs YCSB and TPCC when the current configuration fits
- prints each benchmark's latency log to stdout after the run completes

This is the intended way to run the project in the deployment environment, because the environment captures stdout and returns it as a text file.

You can customize the run without editing the image by setting environment variables before starting the container:

- `REQUEST_ARRIVAL_PATTERN`
- `NANO_SEC_INTERVAL`
- `CORE_CNT`
- `CPU_SET`
- `YCSB_BEFORE_CMD`
- `YCSB_AFTER_CMD`
- `TPCC_BEFORE_CMD`
- `TPCC_AFTER_CMD`


## Results Output

Both benchmark runs write a latency log into `app/build/results/` and the container workflow prints that file to stdout immediately after each benchmark finishes. The file is then deleted inside the script so the next run starts cleanly.
