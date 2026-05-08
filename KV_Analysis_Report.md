# IntarkDB KV 存储分析报告

## 一、IntarkDB KV 功能当前实现详解

### 1. 总体架构

IntarkDB 的 KV 存储采用**三层分层架构**：

```
┌─────────────────────────────────────────────────────┐
│  API 层 (public interface)                          │
│  intarkdb_kv.h / intarkdb_kv.hpp                    │
│  - C API: intarkdb_set/get/del/begin/commit/rollback│
│  - C++ 封装: KvIntarkDB 类                           │
└────────────────────┬────────────────────────────────┘
                     │
┌────────────────────▼────────────────────────────────┐
│  连接层 (connection management)                     │
│  kv_connection.h / kv_connection.cpp                │
│  - KvConnection: 连接管理、参数校验、事务控制        │
│  - 默认操作 SYS_KV 表                                │
│  - 支持 multi 模式（批量操作、不自动提交）           │
└────────────────────┬────────────────────────────────┘
                     │ gstor_put / gstor_get /
                     │ gstor_del / gstor_begin / ...
┌────────────────────▼────────────────────────────────┐
│  存储执行层 (storage executor)                      │
│  gstor_executor.c / gstor_executor.h                │
│  - SYS_KV 表的实际 CRUD 操作                         │
│  - 游标 (cursor) 管理                                │
│  - 键扫描 (scan key) 构建                            │
│  - LOB (大对象) 读写处理                              │
└────────────────────┬────────────────────────────────┘
                     │ knl_internal_insert /
                     │ knl_fetch /
                     │ knl_internal_delete / ...
┌────────────────────▼────────────────────────────────┐
│  zekernel 内核层 (storage kernel)                   │
│  - B+Tree 索引 (主键唯一索引 IX_SYS_KV_001)         │
│  - Buffer Pool (页缓存)                              │
│  - WAL (redo log)                                    │
│  - MVCC (多版本并发控制)                              │
│  - 事务管理 (Read Committed 隔离级别)                │
│  - 物理存储 (数据文件 + 日志文件)                    │
└─────────────────────────────────────────────────────┘
```

### 2. 数据模型

#### SYS_KV 系统表结构

```sql
CREATE TABLE SYS.SYS_KV (
    KEY   VARCHAR(4000) NOT NULL,  -- 主键，最大 4000 字节
    VALUE CLOB          NOT NULL   -- CLOB 类型，最大 4000 字节，支持 LOB 存储
);
-- 同时自动创建唯一索引: IX_SYS_KV_001 ON (KEY)
```

关键常量定义 (gstor_executor.c:44-71):
| 常量 | 值 | 含义 |
|------|-----|------|
| `GS_MAX_KEY_LEN` | 4000 | Key 最大长度(字节) |
| `SYS_KV_KEY_COL_ID` | 0 | KEY 列的列号 |
| `SYS_KV_VALUE_COL_ID` | 1 | VALUE 列的列号 |
| `IX_SYS_KV_01_ID` | 0 | 主键索引在索引集中的槽位 |
| `GSTOR_PUT_TRY_TIMES` | 10 | Put 冲突重试次数 |
| `G_STOR_DEFAULT_COLS` | 2 | 表列数 |

#### 用户自定义 KV 表

用户可通过 `intarkdb_open_table_kv` / `intarkdb_open_memtable_kv` 创建自定义 KV 表，表结构与 SYS_KV 完全相同：
- 列1: `KEY` VARCHAR(4000) NOT NULL
- 列2: `VALUE` CLOB 可选
- 索引: `IX_<表名>_001` UNIQUE ON (KEY)

支持两种模式：
- **普通表** (`gstor_create_table`): 持久化到磁盘，分配于 `USERS` 表空间
- **内存表** (`gstor_create_mem_table`): `is_memory=1`，数据仅驻留内存

### 3. 核心操作实现细节

#### 3.1 PUT 操作 (gstor_put)

流程 (gstor_executor.c:2611-2649):

```
gstor_put(handle, key, key_len, val, val_len)
  │
  ├─ gstor_prepare(session, cursor, lob_buf)
  │    ├─ 释放之前的 LOB 缓冲区
  │    ├─ 关闭之前的游标
  │    └─ 清除会话 SCN (读版本号)
  │
  └─ LOOP (最多 10 次重试)
       ├─ gstor_insert(session, cursor, dc, key, key_len, val, val_len)
       │    ├─ 打开游标 (CURSOR_ACTION_INSERT, 全表扫描模式)
       │    ├─ 构建行数据: row_init → gstor_set_key → gstor_set_value
       │    │    └─ VALUE 列: 非 NULL 时通过 knl_row_put_lob 写入
       │    │        ├─ 数据小 → inline 存储在行内
       │    │        └─ 数据大 → outline 存储, 使用 LOB 定位器
       │    └─ knl_internal_insert(session, cursor)
       │
       ├─ 成功 → return GS_SUCCESS
       ├─ ERR_DUPLICATE_KEY → 执行 gstor_update 更新已存在的行
       │    ├─ 打开游标 (CURSOR_ACTION_UPDATE, 使用索引 IX_SYS_KV_01_ID)
       │    ├─ knl_init_index_scan (精确查找)
       │    ├─ knl_set_scan_key (设置扫描KEY)
       │    ├─ knl_fetch (定位到该行)
       │    ├─ gstor_update_core → 只更新 VALUE 列 (SYS_KV_VALUE_COL_ID)
       │    └─ knl_internal_update
       │
       └─ 更新也失败 (跨会话PK冲突) →
            ├─ 推进 SCN (读已提交在不同会话间不可见)
            ├─ try_times++
            └─ 超过10次 → GS_ERROR
```

**关键特性**:
- **即插即用语义**: KEY 不存在则插入，存在则更新
- **非 multi 模式下自动提交**: 每次 Put/Set/Del 成功后立即 commit
- **冲突重试机制**: 使用 SCN (System Change Number) 推进来处理跨线程 PK 冲突
- **VALUE 存储方式**: 根据大小决定 inline (行内) 或 outline (LOB) 存储

#### 3.2 GET 操作 (gstor_get)

流程 (gstor_executor.c:2674-2691):

```
gstor_get(handle, key, key_len, &val, &val_len, &eof)
  │
  ├─ gstor_prepare(session, cursor, lob_buf)
  ├─ gstor_open_cursor_internal(CURSOR_ACTION_SELECT, IX_SYS_KV_01_ID)
  │    └─ 使用索引扫描模式
  ├─ gstor_make_scan_key(key, key_len, G_STOR_DEFAULT_FLAG)
  │    └─ 构建等值查找的扫描键
  ├─ knl_fetch → 通过 B+Tree 索引定位
  └─ gstor_get_table_row_kv
       ├─ 读取 KEY 列数据
       ├─ 读取 VALUE 列:
       │    ├─ NULL → 返回空值
       │    ├─ inline → 直接从行数据取
       │    └─ outline → 通过 LOB 定位器读取 (knl_read_lob)
       └─ 返回 VALUE 数据
```

**关键特性**:
- 使用 B+Tree 唯一索引 (IX_SYS_KV_001) 进行精确查找
- 时间复杂度 O(log N)
- VALUE 较大时自动使用 LOB 机制读取

#### 3.3 DELETE 操作 (gstor_del)

流程 (gstor_executor.c:2651-2672):

```
gstor_del(handle, key, key_len, prefix, &count)
  │
  ├─ gstor_prepare(session, cursor, lob_buf)
  ├─ gstor_open_cursor_internal(CURSOR_ACTION_DELETE, IX_SYS_KV_01_ID)
  ├─ gstor_make_scan_key(key, key_len, prefix)  -- 支持前缀匹配
  │    └─ prefix=true 时: r_key[key_len] = 0xFF 作为右边界
  ├─ knl_fetch → 定位到第一条匹配的 key
  └─ 循环删除所有匹配项
       ├─ knl_internal_delete(session, cursor)
       ├─ knl_fetch → 下一条
       └─ count++
```

**关键特性**:
- **支持前缀删除**: 设置 `prefix` 标志时可以批量删除具有共同前缀的 key
- 等值删除时 `prefix=0`，只删除精确匹配的一条

#### 3.4 事务操作

```
gstor_begin  → knl_set_session_trans(ISOLATION_READ_COMMITTED)
gstor_commit → knl_commit(session)
gstor_rollback → knl_rollback(session, NULL)
```

- 隔离级别固定为 **Read Committed**
- multi 模式下 (batch begin → multiple operations → commit/rollback):
  - 每次 Put/Set/Del 不自动提交
  - 最终由 commit/rollback 统一处理

#### 3.5 游标和扫描键机制

**gstor_open_cursor_internal**:
- `CURSOR_ACTION_INSERT`: 全表扫描模式 (SCAN_MODE_TABLE_FULL)
- `CURSOR_ACTION_SELECT/UPDATE/DELETE`: 索引扫描模式 (SCAN_MODE_INDEX)，使用 IX_SYS_KV_01_ID

**gstor_make_scan_key** (gstor_executor.c:2523-2566):
- `G_STOR_DEFAULT_FLAG (0)`: 等值查找，右边界=左边界
- `G_STOR_PREFIX_FLAG (1)`: 前缀查找，右边界 = key + 0xFF 填充
- `G_STOR_SEQUENCE_FLAG (2)`: 序列查找，右边界 = key_last_10_chars 填充 '9'

### 4. 存储引擎底层：zekernel 内核

IntarkDB 的 KV 功能建立在 **zekernel** (华为自研嵌入式数据库内核) 之上：

| 组件 | 描述 |
|------|------|
| **B+Tree 索引** | 主键唯一索引, O(log N) 查找, 叶子节点链表支持范围扫描 |
| **Buffer Pool** | 内存页缓存, LRU/LRU2 淘汰策略 |
| **WAL (Redo Log)** | 先写日志保证崩溃恢复 |
| **MVCC** | 多版本并发控制, Row-level 版本链 |
| **LOB 存储** | 大对象(CLOB)使用 inline/outline 混合存储策略 |
| **表空间** | SYS 表空间(系统表) / USERS 表空间(用户表) |

### 5. 当前实现的特征总结

**优点**:
- SQL-like 表模型提供强类型约束
- B+Tree 索引保证高效点查 (O(log N))
- LOB 机制处理 Value 大小不一
- MVCC 提供并发读支持
- 完整 ACID 事务 (虽然 KV 场景隔离级别固定为 Read Committed)

**潜在瓶颈**:
- B+Tree 随机写性能受限于磁盘寻道 (无 LSM-Tree 的顺序写优势)
- Value 存储使用 CLOB，频繁更新大 Value 时写放大高
- 无 Compaction 机制适配置
- 无 Bloom Filter 加速不存在的 Key 查询
- 写冲突时依赖 SCN 推进重试 (最多 10 次)
- 每个操作都 reopen cursor，无 cursor 复用机制

---

## 二、主流 KV 存储实现方法对比

### 1. 数据结构阵营

```
            KV 存储引擎
          ┌─────────────┐
          │             │
    ┌─────▼─────┐  ┌───▼──────────┐
    │  B+Tree   │  │   LSM-Tree   │
    │ (读优化)  │  │  (写优化)    │
    ├───────────┤  ├──────────────┤
    │ LMDB      │  │  LevelDB     │
    │ WiredTiger│  │  RocksDB     │
    │ IntarkDB  │  │  PebblesDB   │
    │  (当前)   │  │  Badger      │
    └───────────┘  └──────────────┘
```

### 2. 关键指标对比

| 维度 | IntarkDB (当前) | LMDB | LevelDB | RocksDB |
|------|----------------|------|---------|---------|
| **数据结构** | B+Tree | COW B+Tree | LSM-Tree | LSM-Tree(优化) |
| **写放大** | 2-5× | 2-10× (小value) | 10-30× | 5-15× |
| **读放大** | 1× (点查) | 1× | 3-7× | 2-5× |
| **点查** | O(log N) | O(log N) | 多层查找 | 多层查找+BF |
| **范围扫描** | 优秀 | 优秀 | 较差 | 中等 |
| **空间放大** | ~1.1× | 1.1-2× | ~1.5× | 1.1-3× |
| **写入方式** | 随机写(页级) | COW顺序写 | 顺序写 | 顺序写 |
| **并发写** | 支持 | 单写者 | 单写者 | 多写者 |
| **WAL** | 有 | 无(COW替代) | 有 | 有 |
| **后台任务** | 无 | 无 | Compaction | Compaction(可配) |
| **事务** | ACID(RC) | ACID(Serializable) | 批量原子写 | SavePoint |
| **内存使用** | Buffer Pool | mmap(OS管理) | LRU Cache | Block Cache |

### 3. 当前 IntarkDB 相比主流方案的主要差距

1. **写性能**: B+Tree 随机写 vs LSM-Tree 顺序写，写密集型场景有明显差距
2. **无 Bloom Filter**: 查询不存在的 Key 需经过完整的 B+Tree 查找
3. **无 KV 分离存储**: 大 Value 写入时 CLOB 机制相对低效
4. **无冷热分离**: 所有数据同等处理，无数据分层
5. **Cursor 复用**: 每次操作都 reopen cursor
6. **前缀扫描**: 当前仅 DELETE 支持前缀，GET 不支持范围查询
7. **批量写入优化**: multi 模式仅控制事务边界，无批量写入优化

---

## 三、测试数据集设计

### 1. 测试维度

```
测试矩阵
├── 数据大小维度
│   ├── 小 KV: key=16B, value=100B
│   ├── 中 KV: key=64B, value=1KB
│   ├── 大 KV: key=128B, value=10KB
│   └── 超大 KV: key=256B, value=100KB
│
├── 数据量维度
│   ├── 微型: 1,000 条
│   ├── 小型: 10,000 条
│   ├── 中型: 100,000 条
│   ├── 大型: 1,000,000 条
│   └── 超大型: 10,000,000 条
│
├── 操作类型维度
│   ├── 纯写 (100% PUT)
│   ├── 纯读 (100% GET)
│   ├── 读写混合 (50/50, 80/20, 20/80)
│   ├── 读写删混合 (40/40/20)
│   └── 范围扫描 (迭代器)
│
├── 数据分布维度
│   ├── 顺序 Key (seq-00000001, seq-00000002, ...)
│   ├── 随机 Key (UUID / 随机字符串)
│   ├── 热点 Key (Zipf分布, α=0.99, 20%key占80%访问)
│   └── 时序 Key (timestamp-based)
│
└── 特殊场景维度
    ├── 批量写入 (batch insert)
    ├── 前缀扫描 (prefix scan)
    ├── 大 Value 写入 (blob)
    └── 多线程并发
```

### 2. 具体测试用例设计

#### 用例组 A: 基础 CRUD 性能

```c
// Test-A1: 顺序写入性能
// 描述: 测量顺序 Key 的插入吞吐
// 参数: key="user_%08d", value=random_string(100B)
// 数据量: 10K, 100K, 1M
// 指标: ops/sec, avg latency, p99 latency

// Test-A2: 随机写入性能
// 描述: 测量随机 Key 的插入吞吐
// 参数: key=random_hex(16B), value=random_string(100B)
// 数据量: 10K, 100K, 1M
// 指标: ops/sec, avg latency, p99 latency

// Test-A3: 随机点查性能
// 描述: 对已存在的数据执行随机点查
// 参数: 数据集 1M key, 查询 100K 次随机 key
// 指标: ops/sec, avg latency, p99 latency, cache命中率

// Test-A4: 更新性能
// 描述: 覆盖更新已存在的 key
// 参数: 数据集 1M key, 更新 100K 次
// 指标: ops/sec, avg latency

// Test-A5: 删除性能
// 描述: 随机删除已存在的 key
// 参数: 数据集 1M key, 删除 100K 个
// 指标: ops/sec, avg latency
```

#### 用例组 B: Value 大小影响

```c
// Test-B1: Value 大小对写性能的影响
// 描述: 固定 Key 大小(16B)，变化 Value 大小
// Value 大小: 16B, 64B, 256B, 1KB, 4KB, 16KB, 64KB, 256KB, 1MB
// 数据量: 每种 1K 条
// 指标: ops/sec, 磁盘写入量/逻辑写入量(写放大)

// Test-B2: Value 大小对读性能的影响
// 描述: 同上数据集，测量点查性能
// 指标: ops/sec, avg latency
```

#### 用例组 C: 事务/批量操作

```c
// Test-C1: 单条 vs 批量写入对比
// 描述: 对比逐条写入 vs begin→N条写入→commit
// 批量大小: 1, 10, 100, 1000, 10000
// 指标: ops/sec, 总时间

// Test-C2: 事务回滚性能
// 描述: begin→N条写入→rollback
// 批量大小: 10, 100, 1000
// 指标: 总时间
```

#### 用例组 D: 并发性能

```c
// Test-D1: 多线程并发读
// 描述: N个线程同时读取(无写入)
// 线程数: 1, 2, 4, 8, 16
// 指标: 总吞吐 ops/sec, 线性扩展比

// Test-D2: 读写混合并发
// 描述: N个读线程 + M个写线程
// 比例: (R:W) = 90:10, 50:50, 10:90
// 指标: 总吞吐, p99 latency, 冲突率
```

#### 用例组 E: 数据分布影响

```c
// Test-E1: 顺序 vs 随机 Key 的写性能对比
// 描述: B+Tree 对顺序 Key 可能有更好的页填充率
// Key: sequential vs random
// 指标: ops/sec, 磁盘文件大小(空间放大)

// Test-E2: Zipf 热点访问
// 描述: Zipf(α=0.99) 分布下 80/20 读写
// 指标: ops/sec, p99 latency, cache命中率
```

#### 用例组 F: 边界/压力测试

```c
// Test-F1: Key 大小边界
// 描述: 测试最大 Key 长度 (接近 4000 字节)
// 指标: 功能正确性, 性能衰减

// Test-F2: Value 为空的 GET
// 描述: 查询不存在的 Key, 测试路径开销
// 指标: ops/sec (反映无 Bloom Filter 的开销)

// Test-F3: 大 Value 频繁更新
// 描述: 更新 100KB 的 Value 100K 次
// 指标: ops/sec, 写放大
```

### 3. 数据生成器伪代码

```python
import random
import string
import time
import struct

def gen_sequential_key(prefix, index, width=8):
    return f"{prefix}_{index:0{width}d}"

def gen_random_key(length=16):
    return ''.join(random.choices(string.ascii_letters + string.digits, k=length))

def gen_random_value(length=100):
    return ''.join(random.choices(string.printable, k=length))

def gen_zipf_keys(num_keys, alpha=0.99, num_accesses=100000):
    # Zipf 分布生成热点访问 key 列表
    pass

def gen_timeseries_key(metric_name, timestamp_ms):
    return f"{metric_name}:{timestamp_ms}"
```

### 4. 测试脚本框架

建议使用 C 语言编写测试程序，直接调用 IntarkDB KV API，集成到 CMake 测试目标中：

```c
// 测试框架结构
typedef struct {
    double ops_per_sec;
    double avg_latency_us;
    double p50_latency_us;
    double p99_latency_us;
    double max_latency_us;
    size_t disk_bytes_written;
    size_t logical_bytes_written;
} benchmark_result_t;

// 工具函数
void start_timer();
double elapsed_ms();
benchmark_result_t run_put_benchmark(kvconn, keys[], values[], int count);
benchmark_result_t run_get_benchmark(kvconn, keys[], int count);
benchmark_result_t run_mixed_benchmark(kvconn, ops[], int count);
```

### 5. 预期输出格式

```
============================================================
Benchmark: KV PUT (Sequential Keys)
============================================================
Key size:      16 bytes
Value size:    100 bytes
Total ops:     1,000,000
Elapsed time:  12.345 seconds
Throughput:    81,004 ops/sec
Avg latency:   12.3 us
P50 latency:   10.1 us
P99 latency:   45.2 us
Max latency:   230.5 us
Write amp:     2.3x (230 MB logical → 530 MB physical)
============================================================
```

---

## 四、后续优化方向（阶段三用）

1. **引入 Bloom Filter** 加速不存在 Key 的查询
2. **KV 分离存储**（Key 在 B+Tree，大 Value 在日志文件）
3. **Cursor 复用池** 减少 cursor open/close 开销
4. **批量写入优化** 合并多个 Put 操作减少 I/O
5. **前缀扫描 API** 提供迭代器式接口
6. **自适应 inline/outline 阈值** 优化 LOB 切换点
7. **写缓冲区** 聚合小写入以减少随机 I/O
