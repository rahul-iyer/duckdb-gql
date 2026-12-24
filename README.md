# DuckGQL

[![Main Extension Distribution Pipeline](https://github.com/rahul-iyer/duckdb-gql/actions/workflows/MainDistributionPipeline.yml/badge.svg)](https://github.com/rahul-iyer/duckdb-gql/actions/workflows/MainDistributionPipeline.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

[Documentation](https://duckgql.com/docs/) · [Browser Playground](https://duckgql.com/) · [ISO GQL Conformance](test/conformance/iso-gql-2024.tsv)

**DuckGQL** is an embedded property-graph engine for **DuckDB v2.0.1**, written in C++17. It compiles both **[ISO/IEC 39075:2024 GQL](https://www.iso.org/standard/76120.html)** and **openCypher** through a single logical IR and cost-based optimizer onto partitioned columnar tables, a persistent typed CSR accelerator, and DuckDB's parallel vectorized execution engine.

---

## Architecture

![DuckGQL Layered Architecture](assets/architecture-layers.svg)

Every query—whether ISO GQL or openCypher—flows through the same 7-layer stack (`L0`–`L6`): dual ANTLR4 parsers lower into one unified AST (`L1`), a shared semantic binder and logical IR (`L2`), a cost-based graph access planner (`L3`), and a physical SQL/CSR compiler (`L4`) backed by partitioned managed tables or zero-copy DuckDB/DuckLake tables (`L5`) running inside DuckDB's vectorized ACID engine (`L6`).

---

## Key Capabilities

- **Dual Query Dialects:** Full ISO/IEC 39075:2024 GQL parser (571 grammar rules, default) and openCypher (`SET query_dialect = 'cypher'`), sharing the same optimizer, statistics, and execution engine.
- **Partitioned Columnar Storage (Default):** Per-label vertex tables and per-edge-type tables with 16K-aligned internal ID slabs for zone-map pruning, compact hash joins, and fast ART point lookups. Legacy shared wide tables remain available via `SET gql_managed_storage = 'wide'`.
- **Persistent Typed CSR & Algorithms:** L2-resident per-edge-type CSR snapshots persisted inside the `.duckdb` file (`CALL gql_build_csr('g')`), accelerating multi-hop traversals, `ANY SHORTEST`, `ALL SHORTEST`, and built-in algorithms listed under [Graph Algorithms](#graph-algorithms).
- **Zero-Copy Relational & DuckLake Projections:** Define typed graphs directly over existing DuckDB or DuckLake tables (`CREATE GRAPH ... FROM TABLES (...)`) with `LIVE` or `PINNED` snapshot policies and `READ_ONLY` / `READ_WRITE` access.
- **Full CRUD & ACID MVCC:** `INSERT` (directed, undirected, match-and-insert), `SET`, `REMOVE`, `[DETACH] DELETE`, and Cypher `MERGE` (`ON CREATE` / `ON MATCH`), all participating in DuckDB transactions.
- **Bulk Graph Import:** High-throughput `COPY GRAPH` from `.csv`, `.csv.gz`, `.csv.zst`, and `.parquet` with automatic schema inference and `ANALYZE GRAPH` fanout statistics.

---

## Benchmarks (SF1, 8 Threads, Same Machine)

| Benchmark | DuckGQL (ISO GQL) | DuckGQL (openCypher) | DuckPGQ 2.0.1 | Ladybug |
|---|---:|---:|---:|---:|
| **LDBC SNB IC1–IC14** *(total median, 14/14 verified)* | **232.2 ms** | 249.4 ms | 298.7 ms | 335.4 ms |
| **LSQB SF1 Q1–Q8** *(total median, 8/8 verified)* | 959.1 ms | **903 ms** | 1,006.5 ms | 13,152.4 ms |
| **LSQB SF1 Q9** *(2-hop anti-join)* | 1,180.5 ms | 1,149 ms | 364.8 ms | **55.5 ms** |

DuckGQL runs on managed graphs with a CSR built by `gql_build_csr`; a new process also takes about 0.3 s once to load it. The openCypher IC queries are the LDBC reference texts and the ISO GQL ones are written for DuckGQL, so that row does not compare the dialects on equal queries. DuckPGQ and Ladybug 0.23.1 were measured earlier for IC1–IC14; for LSQB, DuckPGQ and Ladybug 0.24.1 ran together with DuckGQL's GQL column. DuckLake graphs do not use the CSR and are slower, most of all on Q9.

Counts, `min`, `max` and `DISTINCT` over a fixed-length pattern are grouped down between its edges where graph statistics promise fewer rows (`SET gql_early_aggregation = 'auto' | 'always' | 'never'`), in both dialects.

---

## Install

Install the signed extension directly from DuckDB Community Extensions:

```sql
INSTALL duckgql FROM community;
LOAD duckgql;
```

---

## Quick Start

### 1. Typed Graph & ISO GQL

```sql
CREATE GRAPH social TYPED {
    (Person :Person {id INT64 NOT NULL, name STRING}),
    (Person)-[:KNOWS {since INT32}]->(Person)
};

SESSION SET GRAPH social;

INSERT (a:Person {id: 1, name: 'Ada'})-[:KNOWS {since: 2020}]->(b:Person {id: 2, name: 'Grace'}),
       (b)-[:KNOWS {since: 2022}]->(c:Person {id: 3, name: 'Katherine'});

MATCH p = ANY SHORTEST (a:Person {id: 1})-[:KNOWS]->{1,5}(b:Person {id: 3})
RETURN a.name, b.name, PATH_LENGTH(p) AS hops;
```

### 2. openCypher Dialect (Same Graph & Optimizer)

```sql
SET query_dialect = 'cypher';

MATCH (a:Person {id: 1})-[r:KNOWS*1..2]->(friend:Person)
WHERE a <> friend
RETURN friend.name, count(*) AS paths
ORDER BY friend.name;
```

### 3. Bulk Import, CSR & Graph Algorithms

```sql
CREATE GRAPH network ANY;

COPY GRAPH network FROM (
    VERTICES 'nodes.parquet',
    EDGES 'relationships.parquet'
) FORMAT GRAPH;

CALL gql_build_csr('network');
CALL algo.pagerank('network');
```

#### Graph Algorithms

| Family | `CALL algo.*` |
|---|---|
| Traversal | `bfs`, `dfs`, `sssp`, `weighted_sssp` |
| Centrality | `pagerank`, `personalized_pagerank`, `betweenness` (exact, or estimated with `samples := n`), `closeness`, `degree` |
| Community | `louvain`, `leiden`, `wcc`, `scc`, `k_core`, `triangle_count`, `lcc` |
| Similarity | `node_similarity` (`metric := 'jaccard'`, `'cosine'` or `'overlap'`), `common_neighbors`, `adamic_adar` |
| Embedding | `fastrp`, which returns a `FLOAT[]` per vertex |

Every algorithm accepts `vertex_label` and `edge_label`, and returns the same result for any number of threads. `triangle_count`, `louvain`, `leiden`, `k_core`, the similarity algorithms, `betweenness` and `fastrp` ignore parallel edges and self-loops; `lcc` follows the LDBC Graphalytics definition. As table functions they are available as `FROM system.algo.<name>('graph', ...)`.

### 4. Zero-Copy Graph over DuckDB / DuckLake Tables

```sql
CREATE GRAPH lake_social TYPED {
    (Person :Person {id INT64 NOT NULL, name STRING}),
    (Person)-[:KNOWS {id INT64 NOT NULL, since INT32}]->(Person)
}
FROM TABLES (
    VERTEX TABLE lake.main.person MAP TO NODE TYPE Person KEY (person_id)
        PROPERTIES (person_id AS id, full_name AS name),
    EDGE TABLE lake.main.knows MAP TO EDGE TYPE KNOWS KEY (edge_id)
        SOURCE KEY (src_id) REFERENCES Person TARGET KEY (dst_id) REFERENCES Person
        PROPERTIES (edge_id AS id, since_year AS since)
)
OPTIONS (SNAPSHOT_POLICY 'LIVE', ACCESS_MODE 'READ_WRITE');
```

Graphs over **DuckLake** need no preparation, so a new process can answer its first query quickly:

- Fixed-length patterns push the keys they find into the Parquet scans, which skip files and row groups.
- Path searches load only the edge type and direction they follow: the neighborhood of the start vertices while it is small, otherwise that one edge type. `gql_build_csr` is optional, and only graph algorithms require it. `gql_topology_stats()` shows what was loaded.

Sort edge tables by source key, and also `SET dynamic_or_filter_threshold = 1000` if queries look up more than 50 keys at a time. Over S3 or HTTP, `SET parquet_prefetch_column_gap = 1048576` stops scans from reading across wide columns a query does not use. `element_id()` values differ inside and outside an explicit transaction; use the source key as a lasting identifier.

---

## Memory

CSRs, topologies, algorithm projections and their scratch space count towards DuckDB's `memory_limit`. When memory is short, those that no query is reading are dropped first. A fixed-length pattern that would read more of the CSR than fits runs as ordinary joins instead, which spill to disk: slower, with the same answer. Path searches, `gql_build_csr` and graph algorithms cannot do that, and fail with an `Out of Memory Error` that leaves the database usable. As in DuckDB itself, plan for at least 125 MB per thread.

---

## Configuration

| Option | Default | Values | Description |
|---|---|---|---|
| `query_dialect` | `'gql'` | `'gql'`, `'cypher'` | Active graph query language frontend |
| `gql_managed_storage` | `'partitioned'` | `'partitioned'`, `'wide'` | Per-label/edge-type tables vs. shared wide tables |
| `gql_optimizer` | `'cost'` | `'cost'`, `'legacy'` | Cost-based DP access planner vs. legacy heuristics |
| `gql_graph_layout` | `true` | `true`, `false` | ID-range label pruning and partition statistics |
| `gql_early_aggregation` | `'auto'` | `'auto'`, `'always'`, `'never'` | Push aggregates between pattern edges where statistics promise fewer rows |

---

## Build & Test

Requires **Git**, **CMake**, **C++17**, **Python 3**, and **Make** (targets DuckDB `v2.0.1` and ANTLR `4.13.2`):

```sh
git clone --recurse-submodules https://github.com/rahul-iyer/duckdb-gql.git
cd duckdb-gql

make setup-vcpkg
VCPKG_TOOLCHAIN_PATH="$PWD/vcpkg/scripts/buildsystems/vcpkg.cmake" make release

# Run the DuckDB shell with DuckGQL preloaded
./build/release/duckdb

# Run the SQLLogicTest regression suite
./build/release/test/unittest "test/sql/*"
```

Validate the ISO GQL conformance manifest and formatting:

```sh
python3 scripts/gql_conformance/check_gql_conformance.py
make format-check
```

---

## Documentation & Status

- [Online Documentation](https://duckgql.com/docs/) · [Browser Playground](https://duckgql.com/)
- [ISO/IEC 39075:2024 Conformance Manifest](test/conformance/iso-gql-2024.tsv)
- DuckGQL is under active development; check the conformance manifest for exact ISO GQL feature-family status.

## License

Released under the [MIT License](LICENSE).
