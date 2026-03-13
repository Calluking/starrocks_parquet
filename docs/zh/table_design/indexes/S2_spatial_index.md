---
displayed_sidebar: docs
sidebar_position: 65
---

# S2 空间索引

本文介绍 StarRocks 的 S2 空间索引功能，以及如何使用该功能加速多边形范围查询。

:::note

该功能为实验性功能，使用前需要手动开启。

:::

## 概述

S2 空间索引是一种空间索引类型，用于加速对存储点几何数据的列进行的多边形范围查询（`ST_Contains`）。该索引利用 Google 的 S2 几何库，在数据写入时将点映射为 S2CellId，然后以有序数组存储，以便在查询时进行高效的二分查找范围查询。这种方式可以在执行开销较大的 `ST_Contains` 精确计算之前，基于空间邻近性缩小候选行的范围。

### 适用场景

S2 空间索引适用于以下场景：

- 需要对大量点几何数据执行多边形范围查询（例如 `ST_Contains`）。
- 点数据以二进制编码的几何形式存储（即 `ST_GeomFromText('POINT(...)')` 的输出）。
- 希望在精确空间计算之前通过修剪不匹配的行来降低查询延迟。

### 工作原理

在**写入时**，当数据写入带有 S2 索引的表时，每个点几何数据会被解码并映射为一个 S2CellId。这些 `(cell_id, row_id)` 对经过排序后存储在与 Segment 数据并列的 `.s2pi` 文件中。

在**查询时**，当查询包含 `ST_Contains(<polygon>, <column>)` 时：

1. FE 优化器检测到该模式并将空间搜索选项附加到 Scan 算子上。
2. 对于每个 Segment，BE 计算查询多边形的 S2 Cell 覆盖，并对有序索引条目执行二分查找范围查询。
3. 候选行 ID 被聚合为页对齐的范围，以保持列存的 I/O 效率。
4. 原始的 `ST_Contains` 谓词仅在候选行上进行精确过滤计算。

选择性检查确保如果某个 Segment 中超过 30% 的行匹配，则跳过索引，转而使用顺序全扫描，这对于非选择性查询更加高效。

## 使用方法

### 前提条件

在创建 S2 索引之前，您需要将 FE 配置项 `enable_experimental_s2_index` 设置为 `true` 以启用该功能。

执行以下语句动态开启该功能：

```SQL
ADMIN SET FRONTEND CONFIG ("enable_experimental_s2_index" = "true");
```

如需永久生效，请在 FE 配置文件 `fe.conf` 中添加 `enable_experimental_s2_index = true` 并重启 FE。

### 约束条件

- **列类型**：索引列必须为 `VARCHAR`、`CHAR`、`STRING` 或 `VARBINARY` 类型。
- **列数据**：列必须包含二进制编码的点几何数据（即 `ST_GeomFromText('POINT(...)')` 的输出）。
- **表类型**：仅支持 `DUPLICATE KEY` 和 `PRIMARY KEY` 表。

### 创建 S2 索引

您可以在建表时创建 S2 索引，也可以为已有表添加 S2 索引。

#### 建表时创建 S2 索引

```SQL
CREATE TABLE geo_table (
    id BIGINT,
    location VARBINARY,
    INDEX idx_s2 (location) USING S2
) ENGINE=OLAP
DUPLICATE KEY(id)
DISTRIBUTED BY HASH(id);
```

#### 为已有表添加 S2 索引

```SQL
CREATE INDEX idx_s2 ON geo_table (location) USING S2;
```

### 使用 S2 索引加速查询

创建 S2 索引后，使用 `ST_Contains` 的多边形范围查询会自动被加速，无需特殊的查询语法。

```SQL
-- 插入点几何数据
INSERT INTO geo_table VALUES (1, ST_GeomFromText('POINT(121.47 31.23)'));
INSERT INTO geo_table VALUES (2, ST_GeomFromText('POINT(116.40 39.90)'));

-- 多边形范围查询（通过 S2 索引加速）
SELECT * FROM geo_table
WHERE ST_Contains(
    ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'),
    location
);
```

优化器识别以下几何构造函数以进行 S2 索引加速：

- `ST_GeomFromText`
- `ST_GeometryFromText`
- `ST_PolyFromText`
- `ST_PolygonFromText`
- `ST_LineFromText`
- `ST_LineStringFromText`

### 验证 S2 索引使用

使用 `EXPLAIN` 验证查询计划中是否使用了 S2 索引：

```SQL
EXPLAIN SELECT * FROM geo_table
WHERE ST_Contains(
    ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'),
    location
);
```

如果 S2 索引被使用，计划输出中的 `OlapScanNode` 会包含空间搜索选项。

### 删除 S2 索引

```SQL
DROP INDEX idx_s2 ON geo_table;
```
