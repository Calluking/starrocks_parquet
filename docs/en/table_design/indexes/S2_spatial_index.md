---
displayed_sidebar: docs
sidebar_position: 65
---

# S2 Spatial Index

This topic introduces the S2 Spatial Index feature of StarRocks and how to accelerate polygon range queries with it.

:::note

This feature is experimental. You must enable it before use.

:::

## Overview

The S2 Spatial Index is a spatial index type that accelerates polygon range queries (`ST_Contains`) on columns storing point geometries. It leverages Google's S2 geometry library to map points to S2CellIds at data ingestion time, then stores them as a sorted array for efficient binary-search range queries at query time. This narrows down candidate rows based on spatial proximity before the expensive `ST_Contains` evaluation.

### Use cases

The S2 Spatial Index is suitable for scenarios where:

- You need to perform polygon range queries (for example, `ST_Contains`) on a large dataset of point geometries.
- The point data is stored as binary-encoded geometries (output of `ST_GeomFromText('POINT(...)')`).
- You want to reduce query latency by pruning non-matching rows before the exact spatial computation.

### How it works

At **write time**, when data is ingested into a table with an S2 index, each point geometry is decoded and mapped to an S2CellId. These `(cell_id, row_id)` pairs are sorted and stored in a `.s2pi` file alongside the segment data.

At **query time**, when a query contains `ST_Contains(<polygon>, <column>)`:

1. The FE optimizer detects the pattern and attaches spatial search options to the scan operator.
2. For each segment, the BE computes an S2 cell covering of the query polygon and performs binary-search range lookups on the sorted index entries.
3. Candidate row IDs are aggregated into page-aligned ranges, preserving column-store I/O efficiency.
4. The original `ST_Contains` predicate is evaluated only on the candidate rows for exact filtering.

A selectivity check ensures that if more than 30% of rows in a segment match, the index is skipped in favor of a sequential full scan, which is more efficient for non-selective queries.

## Usage

### Prerequisites

Before creating S2 indexes, you must enable the feature by setting the FE configuration item `enable_experimental_s2_index` to `true`.

Execute the following statement to enable it dynamically:

```SQL
ADMIN SET FRONTEND CONFIG ("enable_experimental_s2_index" = "true");
```

To enable it permanently, add `enable_experimental_s2_index = true` to the FE configuration file `fe.conf` and restart FE.

### Constraints

- **Column type**: The indexed column must be `VARCHAR`, `CHAR`, `STRING`, or `VARBINARY`.
- **Column data**: The column must contain binary-encoded point geometries (output of `ST_GeomFromText('POINT(...)')`).
- **Table type**: Only `DUPLICATE KEY` and `PRIMARY KEY` tables are supported.

### Create S2 index

You can create an S2 index when creating a table, or add one to an existing table.

#### Create S2 index at table creation

```SQL
CREATE TABLE geo_table (
    id BIGINT,
    location VARBINARY,
    INDEX idx_s2 (location) USING S2
) ENGINE=OLAP
DUPLICATE KEY(id)
DISTRIBUTED BY HASH(id);
```

#### Add S2 index to an existing table

```SQL
CREATE INDEX idx_s2 ON geo_table (location) USING S2;
```

### Query with S2 index

Once an S2 index is created, polygon range queries using `ST_Contains` are automatically accelerated. No special query syntax is required.

```SQL
-- Insert point geometries
INSERT INTO geo_table VALUES (1, ST_GeomFromText('POINT(121.47 31.23)'));
INSERT INTO geo_table VALUES (2, ST_GeomFromText('POINT(116.40 39.90)'));

-- Polygon range query (accelerated by S2 index)
SELECT * FROM geo_table
WHERE ST_Contains(
    ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'),
    location
);
```

The following geometry constructor functions are recognized by the optimizer for S2 index acceleration:

- `ST_GeomFromText`
- `ST_GeometryFromText`
- `ST_PolyFromText`
- `ST_PolygonFromText`
- `ST_LineFromText`
- `ST_LineStringFromText`

### Verify S2 index usage

Use `EXPLAIN` to verify that the S2 index is being used in a query plan:

```SQL
EXPLAIN SELECT * FROM geo_table
WHERE ST_Contains(
    ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'),
    location
);
```

If the S2 index is being used, the plan output will include spatial search options in the `OlapScanNode`.

### Drop S2 index

```SQL
DROP INDEX idx_s2 ON geo_table;
```
