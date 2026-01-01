# TreeGen — Unlabeled Rooted Tree Generator with Constraints

## Overview

TreeGen is a high‑performance C++20 project for **enumerating unlabeled rooted trees** under structural constraints:

* **Exactly `N` nodes**
* **At most `M` leaves**
* **Children are unordered** (trees equivalent up to permutation are generated once)

The core design goals are:

* **Correctness by construction** via canonical ordering and hash‑consing
* **Scalability on CPUs** using multithreading
* **Extensibility** through a clean callback‑based API
* **Deterministic behavior** for counting, benchmarking, and testing

The project deliberately favors **algorithmic clarity and structural guarantees** over brute‑force generation.

---

## Mathematical Model

### What Is Being Generated?

* Trees are **rooted** and **unlabeled**.
* Two trees are considered the same if one can be transformed into the other by **permuting children**.
* Each tree is uniquely identified by its **topology**, not by node identities.

This corresponds to the classical combinatorial object of **unlabeled rooted trees** with an additional **leaf constraint**.

### Canonical Representation

Every tree is represented internally by:

* A **multiset of child subtree IDs**
* Stored in **non‑decreasing canonical order**

This guarantees:

* No duplicates up to permutation
* Structural equality is a simple ID comparison

---

## High‑Level Architecture

The system is structured around five main components:

1. **Partition generation**
2. **Interned tree catalog (hash‑consing)**
3. **Tree enumeration engine**
4. **Callbacks and output policies**
5. **Parallel scheduling and benchmarking**

Each layer is intentionally separated to allow independent reasoning and testing.

---

## 1. Integer Partitions

### Purpose

Tree construction is recursive:

> A tree of size `N` is built from child subtrees whose sizes sum to `N‑1`.

Therefore, the first step is to enumerate **all integer partitions of `N‑1`**.

### Example

For `N = 5`:

```
4
3 + 1
2 + 2
2 + 1 + 1
1 + 1 + 1 + 1
```

Each partition corresponds to a **shape of children sizes** under the root.

### Why Partitions Are Rebuilt

Partitions are **size‑local**:

* Partitions of `N‑1` are only relevant when building trees of size `N`
* They are cheap to compute compared to tree combination

Hence, partitions are generated on demand rather than stored globally.

---

## 2. Interned Tree Catalog (Hash‑Consing)

### Motivation

Tree enumeration explodes combinatorially. Without deduplication:

* The same subtree shape would be rebuilt thousands of times
* Structural comparison would be expensive

### Solution: Hash‑Consing

Each unique tree topology is:

* Assigned a **stable integer ID**
* Stored exactly **once** in a global catalog

Interning ensures:

* Structural equality ⇔ same ID
* Cheap reuse of subtrees
* Fast canonicalization

### Stored Metadata Per Tree

For each interned tree ID:

* Total number of nodes
* Number of leaves
* Canonical ordered list of child IDs

This metadata enables fast pruning and validation.

---

## 3. Tree Enumeration Engine

### Core Algorithm

For a fixed `N`:

1. Generate partitions of `N‑1`
2. For each partition:

   * Iterate over **combinations of child IDs**
   * Enforce canonical non‑decreasing order
   * Sum leaf counts and prune if `> M`
3. Intern each valid tree
4. Emit results through callbacks

### DFS Without Recursion

Enumeration is implemented as an **explicit stack‑based DFS**, avoiding recursion:

* Better control over memory
* Easier parallelization
* No risk of stack overflow

---

## 4. Callbacks and Output Policies

### Callback Contract

User code interacts with TreeGen via callbacks:

```cpp
bool callback(std::size_t tree_id);
```

* Return `true` → continue enumeration
* Return `false` → stop early

### Built‑In Callback Types

* **Counting**: increment counters only
* **Formatting**: convert trees to parenthesis strings
* **Printing**: write results via a thread‑safe writer

### Why Callbacks Matter

Callbacks allow:

* Zero‑cost abstraction (inlined templates)
* No dependency of the generator on I/O or formatting
* Easy benchmarking and testing

---

## 5. Parallel Execution Model

### Parallelization Strategy

Parallelism is applied at **coarse granularity**:

* Independent partitions
* Independent prefix branches

Each thread:

* Enumerates disjoint subsets of the search space
* Interns results into shared structures

### Thread Safety

* Interning uses synchronization
* Output is serialized via a dedicated writer thread

This design prioritizes **correctness and determinism** over lock‑free complexity.

---

## Why CUDA Is *Not* a Good Fit

Although TreeGen is computationally intensive, it is **not GPU‑friendly** by nature.

### 1. Highly Irregular Control Flow

* Deep DFS with pruning
* Variable‑length partitions
* Branching depends on runtime structure

GPUs suffer massive warp divergence under such patterns.

### 2. Dynamic Data Structures

TreeGen relies heavily on:

* Hash tables (interning)
* Variable‑length vectors
* Dynamic memory growth

These map poorly to CUDA’s memory and execution model.

### 3. Low Arithmetic Intensity

* Very little floating‑point math
* Mostly pointer chasing, comparisons, and branching

GPUs excel at dense numerical kernels, not symbolic enumeration.

### 4. Fine‑Grained Synchronization

* Frequent interning lookups
* Global uniqueness guarantees

Achieving this on GPU would require complex global atomics or custom hash tables, often slower than CPU execution.

### 5. Poor Data Reuse Across Threads

Each enumeration path explores a unique topology:

* Minimal shared computation
* Limited benefit from SIMT execution

### Bottom Line

TreeGen is a **classic example of a workload where CPUs outperform GPUs**, especially when:

* Using many cores
* Exploiting cache locality
* Leveraging flexible control flow

Hybrid CPU+GPU approaches may help for **bulk counting only**, but full enumeration is fundamentally CPU‑bound.

---

## Build and Run Guide

### Requirements

* C++20 compiler (GCC ≥ 11, Clang ≥ 14 recommended)
* CMake ≥ 3.20
* A POSIX-like environment (Linux / WSL2 are typical)

### Build

```bash
mkdir -p build
cd build
cmake ..
cmake --build . -j
```

### Run

The executable takes a small set of flags, some of which define the problem size (--NodeCount, --MaxLeaves), these are mandatory. The rest are optional and have reasonable defaults.

```bash
./treegen --NodeCount=N --MaxLeaves=M [--threads=threads] [--bench=print|format|compute] [--policy=concurrent|serialized] \
        [--printer=rootids|parens|ascii|none] [--tests] [--examples]
```

### Optional Flags

#### `--bench=print|format|compute`

Selects what the benchmark harness does during enumeration.

* `compute` — **fastest** mode. Runs the compute-only callback path (used for counting / checksum-style benchmarking).
* `format` — constructs renderings (string materialization work is included in timings).
* `print` — prints output (I/O dominates for non-trivial sizes; expect large slowdowns).

#### `--policy=concurrent|serialized`

Selects the callback policy used by the parallel enumerator.

* `concurrent` — multiple worker threads may invoke the callback concurrently. Your callback must be thread-safe.
* `serialized` — the enumerator ensures callback invocations are serialized, simplifying user callbacks at the cost of potential throughput.

#### `--printer=rootids|parens|ascii|none`

Controls what is emitted when the benchmark is configured to produce output.

* `none` — do not emit formatted output.
* `rootids` — emit the root ID(s) representation.
* `parens` — emit parenthesis encoding.
* `ascii` — emit a simple ASCII rendering.

Notes:

* Choosing `parens` or `ascii` increases callback cost (string building) and may dominate runtime.
* Choosing `print` (bench) with any non-`none` printer tends to be I/O-bound.

#### `--tests`

Runs the built-in unit tests and exits.

```bash
./treegen --tests
```

#### `--examples`

Runs a small example suite that varies bench/printer/policy combinations and prints their results.

```bash
./treegen --NodeCount=7 --MaxLeaves=2 --threads=8 --examples
```

## Testing

* Built‑in known values validate correctness

The project is designed so **algorithmic correctness can be tested independently of performance**.

---

## Design Philosophy (Summary)

* Favor **mathematical invariants** over post‑hoc filtering
* Favor **IDs and canonical forms** over structural comparisons
* Favor **CPU parallelism** over forced GPU usage
* Favor **clarity and extensibility** over premature optimization

---

## Build and Run

### Quick start (recommended)

```bash
make build
make run ARGS="--NodeCount=7 --MaxLeaves=2 --threads=4 --policy=concurrent --printer=parens"
```

### Run unit tests
The unit tests are run as part of the CTest target, which is built by default.

```bash
make test
```

### Run the built-in example suite

The example suite varies `--policy` and `--printer` and prints timing summaries.

```bash
make examples
```
or
```bash
make run ARGS="--NodeCount=7 --MaxLeaves=2 --threads=4 --examples"
```

## Makefile Targets and “Build Styles”

The Makefile wraps CMake and provides a consistent workflow. Most options are selected by passing `CMAKE_FLAGS=...`
to `make build` (or any target that depends on `build`).

### Common targets

- `make build`  
  Configures and builds (Release by default) into `./build/`.

- `make run ARGS="..."`  
  Runs `./build/treegen` with the provided CLI `ARGS`.

- `make test` (alias of `make ctest`)  
  Builds and runs the registered CTest target (`treegen --tests`).


## Command Line Interface Summary

Required flags:

- `--NodeCount=<std::size_t>`: number of nodes `N` (must be ≥ 1)
- `--MaxLeaves=<std::size_t>`: maximum leaves `M` (must be ≥ 0)

Optional flags:

- `--threads=<std::size_t>`: number of CPU threads for enumeration (default `1`)
- `--policy=concurrent|serialized`: callback invocation policy (default `concurrent`)
- `--printer=rootids|parens|ascii|none`: built-in rendering mode (default `none`)
- `--tests`: run unit tests and exit
- `--examples`: run the example/benchmark sweep and exit

Examples:

```bash
# Enumerate with ASCII output, serialized callbacks
make run ARGS="--NodeCount=6 --MaxLeaves=3 --threads=4 --policy=serialized --printer=ascii"

# Just count/benchmark (printer=none)
make run ARGS="--NodeCount=10 --MaxLeaves=4 --threads=8 --printer=none"
```
