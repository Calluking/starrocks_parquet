---
displayed_sidebar: docs
---

# ST_Contains



Checks whether the geometric figure shape1 can fully contain shape2.

If the column used in `shape2` has an [S2 Spatial Index](../../../table_design/indexes/S2_spatial_index.md), polygon range queries with `ST_Contains` are automatically accelerated. The S2 index narrows down candidate rows based on spatial proximity before the exact `ST_Contains` evaluation. To use this feature, the `enable_experimental_s2_index` FE configuration must be enabled.

## Syntax

```Haskell
BOOL ST_Contains(GEOMETRY shape1, GEOMETRY shape2)
```

## Examples

```Plain Text
MySQL > SELECT ST_Contains(ST_Polygon("POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))"), ST_Point(5, 5));
+----------------------------------------------------------------------------------------+
| st_contains(st_polygon('POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))'), st_point(5.0, 5.0)) |
+----------------------------------------------------------------------------------------+
|                                                                                      1 |
+----------------------------------------------------------------------------------------+

MySQL > SELECT ST_Contains(ST_Polygon("POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))"), ST_Point(50, 50));
+------------------------------------------------------------------------------------------+
| st_contains(st_polygon('POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))'), st_point(50.0, 50.0)) |
+------------------------------------------------------------------------------------------+
|                                                                                        0 |
+------------------------------------------------------------------------------------------+
```

## keyword

ST_CONTAINS,ST,CONTAINS
