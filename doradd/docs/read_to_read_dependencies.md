# Read-to-Read Dependencies in Chain

## Summary

The chain pipeline currently builds task dependencies inside `ChainTransaction::parse_and_process()` in `doradd/app/chain.cc`. Each transaction collects the cowns it touches and passes them into Verona RT through `when(...)`, which turns that argument list into the dependency set for the task.

The key issue is that some operations include read-only objects in that dependency set. That makes independent reads wait on each other even when there is no real conflict.

## What Was Found

1. `build_pipelines(...)` in `doradd/src/doradd/pipeline.hpp` only starts the scheduler and worker threads. It does not decide dependencies.
2. `prepare_cowns()` in `doradd/app/chain.cc` resolves transaction parameters into cown pointers, but it does not itself create DAG edges.
3. `parse_and_process()` in `doradd/app/chain.cc` is the dependency decision point because it calls `when(...)`.
4. The Verona RT `when(...)` API in `external/verona-rt/src/rt/cpp/when.h` uses the passed cowns as the wait set for the task.
5. In the chain workload, the runtime body for the `Nft`, `P2p`, and `Dex` branches does not need to hold the objects in the dependency set if the access is read-only or otherwise non-conflicting.

## Why Reads Serialize Today

The task graph is conservative: if two requests pass the same class of cowns into `when(...)`, Verona RT treats them as dependent. That is correct for writes, but it is too strict for pure reads.

For the chain workload, the main symptom is that independent read-only requests can end up queued behind each other because they are all treated as if they might conflict.

## Current Implementation State

The first implementation step has already been applied in `doradd/app/chain.cc`.

- The `P2p` branch now uses an empty `when()` dependency set.
- The unused cown lookups were removed from that branch.
- This means `P2p` requests no longer serialize through artificial dependency edges.

## Suggested Plan

1. Classify each transaction branch in `doradd/app/chain.cc` as read-only, write-only, or mixed.
2. Keep `prepare_cowns()` as the pointer-materialization step, but only feed conflict-bearing objects into `when(...)`.
3. Leave pure read paths with an empty dependency set or with only the objects that can actually conflict.
4. For mixed workloads, keep the write set in the dependency list and exclude objects that are only being read.
5. Adjust `doradd/app/chain/macros.hpp` only if the `Mixed` macro path needs a smaller generated argument list.
6. Avoid changing the scheduler in `doradd/src/doradd/pipeline.hpp` unless the dependency split exposes an unrelated runtime issue.

## Verification Plan

1. Build the touched target and confirm the chain app still compiles.
2. Run two independent read-only operations and confirm they no longer block each other.
3. Run a true read/write conflict on the same object and confirm the write still waits.
4. Check the mixed transaction path to ensure its generated dependency list still matches the intended write set.

## Notes

The immediate goal is not to remove all dependencies. The goal is to remove only artificial read-to-read dependencies while preserving correct ordering for real conflicts.