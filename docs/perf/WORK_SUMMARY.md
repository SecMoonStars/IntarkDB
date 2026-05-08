# 工作摘要 — IntarkDB KV 存储优化

## 用户背景
- 学生，毕业论文课题：IntarkDB KV 存储优化
- 三个优化阶段，每个阶段独立分支

## 分支与状态

| 阶段 | 分支 | 状态 | 核心改动 |
|------|------|------|----------|
| Phase 1 | `feat/kv-fast-path` | 已 commit，已推送 | KV 执行路径轻量化（缓存元数据+内联行构建） |
| Phase 2 | `feat/tls-handle-pool` | 已 commit，已推送 | 资源句柄池 TLS 缓存（减少全局 spinlock） |
| Phase 3 | `feat/kv-batch-write` | 已 commit，已推送 | KV 批量写入（N 次 put 合并为单个 begin/commit） |
| **统一** | **`feat/kv-optimization-unified`** | **已 commit，已推送** | **三阶段合并 + 文档（当前主分支）** |

所有分支基于 `7bd9fac` (master)，各自独立开发。于 2026-05-08 合并为 `feat/kv-optimization-unified`，三阶段零冲突合并。

### 合并历史

```
70d666d docs: add performance test report, test program, and work summary
9a6eae6 merge: Phase 2 - TLS handle pool caching optimization
772b250 merge: Phase 1 - KV fast path optimization
b185856 feat: KV batch write optimization and pre-existing kernel build fixes
2df73df feat: TLS-based handle pool caching to reduce global spinlock contention
b631154 feat: KV fast path optimization - cache metadata and inline row building
```

### 远程仓库

- GitHub: https://github.com/SecMoonStars/IntarkDB
- 已推送分支: `feat/kv-optimization-unified`, `feat/kv-fast-path`, `feat/tls-handle-pool`, `feat/kv-batch-write`

## 构建要求（所有分支通用）

cmake 参数:
- `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`（zlib CMake 4.x 兼容）
- `-DSTATISTICS=OFF`（内核 statistics 代码有残留编译错误）
- `-DENABLE_INTARK_LITE=ON`（嵌入式模式，否则 REDO_SPACE_SIZE < LOG_MIN_SIZE 导致启动失败）

编译修复（master 和 feat/kv-fast-path / feat/tls-handle-pool 需要手动应用）:
- `CMakeLists.txt`: `add_link_options(-pie)` → `set(CMAKE_EXE_LINKER_FLAGS "... -pie")`（GCC 15 不兼容）
- `src/storage/gstor/zekernel/kernel/include/session_defs.h`: 添加 `SESSION_ID_STATS = 12, SESSION_ID_TMP_STAT = 13`
- `src/storage/gstor/zekernel/kernel/statistics/knl_rstat.c`: 移除 `TABLE_TYPE_MEMORY_DISK_HEAP` 引用
- `src/storage/gstor/gstor_handle.c`: `knl_alloc_sys_sessions` 和 `knl_free_sys_sessions` 中添加 STATS session 分配/释放

feat/kv-batch-write 已包含以上全部修复。

## 已知问题（预存在，非优化引入）

1. **UPDATE bug**: `gstor_update_core` 更新已存在的 KV 键时报 "row size too large, max_row_size=7936"。确认存在于 master 分支。
2. **内核 _STATISTICS 残留**: `_STATISTICS` 宏启用时代码引用不存在的符号 (`SESSION_ID_STATS` 等)。STATISTICS=OFF 可规避。

## Phase 3 实现细节

调用链:
```
intarkdb_batch_set(keys, vals, count)    [intarkdb_kv-c.cpp]
  → KvConnection::BatchSet()            [kv_connection.cpp]
    → gstor_kv_batch_put(pairs, count)  [gstor_executor.c]
      → gstor_begin()                   // 单次事务
      → loop: gstor_put() per pair
      → gstor_commit()                  // 单次 WAL 提交
```

修改文件 (feat/kv-batch-write):
- `src/storage/gstor/gstor_executor.h` — `kv_batch_pair_t` 结构体 + `gstor_kv_batch_put` 声明
- `src/storage/gstor/gstor_executor.c` — `gstor_kv_batch_put` 实现
- `src/compute/kv/kv_connection.h` — `BatchSet` 声明
- `src/compute/kv/kv_connection.cpp` — `BatchSet` 实现
- `src/compute/kv/intarkdb_kv.h` — C API `intarkdb_batch_set` 声明
- `src/compute/kv/intarkdb_kv-c.cpp` — C API + C++ wrapper 实现
- `src/compute/kv/intarkdb_kv.hpp` — `KvIntarkDB::BatchSet`

## 性能测试

测试程序: `docs/perf/perf_test.c`（编译时 Phase 3 分支加 `-DHAS_BATCH_SET`）
测试报告: `docs/perf/perf_report.md`

### 核心结果

| 指标 | 基线(master) | Phase 1 | Phase 2 | Phase 3 |
|------|-------------|---------|---------|---------|
| GET ops/s | 36,169 | 37,358 (+3.3%) | 37,133 (+2.7%) | 36,710 (+1.5%) |
| Handle Pool ST (c/s) | 1,113,649 | 1,441,239 (+29.4%) | 1,510,324 (+35.6%) | 1,316,195 (+18.2%) |
| Batch vs Individual | N/A | N/A | N/A | 1.9x speedup |

注意: 上述数值在 INTARK_LITE 模式测得（写操作受 WAL 刷盘限制），非 LITE 模式下绝对值和加速比都会更高。

## 已完成工作 (截至 2026-05-08)

- [x] Phase 1: KV 执行路径轻量化
- [x] Phase 2: TLS 句柄池并发优化
- [x] Phase 3: KV 批量写入优化
- [x] 三阶段优化合入统一分支 (`feat/kv-optimization-unified`，零冲突)
- [x] 各分支推送到 GitHub (SecMoonStars/IntarkDB)
- [x] UPDATE bug 确认：预存在 bug，非优化引入

## 后续可能的工作

- Phase 4: 修复预存在的 UPDATE bug（内核 gstor_update_core 行大小问题）
- 论文如需三优化叠加数据：在统一分支重新跑综合性能测试
- 非 LITE 模式下重新跑性能测试（获取更显著对比数据）
- 物理 Linux 机器上验证多线程场景

## 文件索引

- 测试程序: `docs/perf/perf_test.c`
- 性能报告: `docs/perf/perf_report.md`
- Phase 3 功能测试: `/tmp/test_batch.c`（临时文件）
- 构建目录: `build/`
