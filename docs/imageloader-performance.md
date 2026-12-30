# imageloader 性能记录

本文件只记「量了什么、怎么量的、数字是多少」，能力边界与设计约束见 `README.md` 与 `docs/design.md`；
`docs/design.md` 第 18 节只保留阶段性结论，明细以本文件为准。

## 测量环境

| 项 | 值 |
| --- | --- |
| CPU | Intel Core i7-8700 @ 3.20 GHz，6 核 12 线程 |
| 内存 | 16 GB |
| 系统 | Windows 10 专业版 22H2（10.0.19045） |
| 编译器 | MSVC（Visual Studio 2022，`cmake --build build --config Release`） |
| 构建选项 | `-DIMAGELOADER_BUILD_TESTS=ON -DIMAGELOADER_BUILD_BENCH=ON`，zlib/libde265/dav1d 均可用 |
| 工作池线程数 | `clamp(12-1,1,8)` = 8；采样行带数同样上限 8 |

## 怎么量

```powershell
# 配置（一次）
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 `
      -DIMAGELOADER_BUILD_TESTS=ON -DIMAGELOADER_BUILD_BENCH=ON
cmake --build build --config Release --parallel

# 基准：合成 tiled BigTIFF + 逐视口 READ_VIEW
.\build\Release\imageloader_bench.exe --size 8192  --views 8
.\build\Release\imageloader_bench.exe --size 32768 --views 8

# 复用已生成的图（省掉生成与写盘时间）
.\build\Release\imageloader_bench.exe --size 8192 --views 8 --file <path>.tif --reuse
```

`imageloader_bench` 报每个视口的耗时、`tiles_hit/decoded/missing`、读盘字节与吞吐，最后用 1:1 `NEAREST`
小窗对照生成公式抽查像素（`correctness spot check: ok` 才算数）。它不是 CTest 用例，默认写 32K 图约 3.2 GiB 临时文件。

耗时口径：`ms` 是单次 `READ_VIEW` 的端到端时间（含缺块解码 + 采样 + 直接写宿主缓冲），
`first frame` 是第一个视口的耗时，`p50/p95/max` 是同一轮所有视口的分布。

### 硬件块（`imageloader_hw_bench`）

D3D12 一块的耗时按形态拆开量，三种形态对应三次改动（`-DIMAGELOADER_BUILD_HW_BENCH=ON` 且
`IMAGELOADER_WITH_D3D12=ON`，不进 CTest）：

```powershell
cmake -S . -B build-d3d12 -G Ninja -DIMAGELOADER_WITH_D3D12=ON `
      -DIMAGELOADER_D3D12_DECODE_HEVC=ON -DIMAGELOADER_BUILD_TESTS=ON `
      -DIMAGELOADER_BUILD_HW_BENCH=ON
cmake --build build-d3d12 --target imageloader_hw_bench --parallel 4
.\build-d3d12\openjpeg\bin\imageloader_hw_bench.exe s_3840x2160_8b_420.265 3840 2160 20
```

`fresh` = 每轮新建 33 MB 瓦片（回收池之前的样子）、`warm` = 复用暖缓冲（方案 A）、
`borrow + host copy` = transient 借用映射区 + 一次行拷（方案 B，`READ_TILE` 未命中的真实路径）。
四行 FNV-1a 必须完全一致（4K 为 `bd355551e739db71`），否则比较无效。低于 4K 时它自己也提示无意义。

| 日期 | 构建/改动 | fresh | warm | borrow + 行拷 | 备注 |
| --- | --- | --- | --- | --- | --- |
| 2026-12-2x | GPU 换算（Q32）落地后 | 47.60 | — | — | allocator/list 每块新建，`pool+record` 8.6~9.8 ms |
| 2026-12-2x | 池化 allocator+command list | 30.9~31.1 | — | — | `pool+record` → 0.04 ms |
| 2026-12-2x | 池预算只比 `IdleBytes()` | 29.3 | — | — | 4K 工作集 ≈60 MB 卡进 64 MiB |
| 2026-12-29 | 方案 A + 方案 B（`32d4a3e`） | 27.54 | 21.45 | 22.25 | 三条路径同哈希 |
| 2026-12-29 | 同上，同日复测三次取中位 | 30.6~35.7 | 22.7~26.5 | 23.6~25.3 | 整机偏慢 5~15%，三条同时变慢、哈希不变 → 机器状态而非回归 |

（同一块在 1080p 上 `convert-wait` 2.5 GB/s、4K 2.8 GB/s，与暖目标 memcpy 8.4 GB/s 的差距说明回读
已经是 PCIe 带宽地板；`assign` 从 7~9 ms 降到 0（借用）或 ~4 ms（暖缓冲）后，剩下的就是解码 3.7 ms
加回读 12~13.9 ms。）

## 汇总（每次改动只追加行，不改旧数字）

| 日期 | 改动 | 图 | 视口 | 1:1 首屏 | 4× 缩小 | 均值 | 瓦片（hit/decoded） | 读盘 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 2026-12-2x | P0-4 基准首次量（见 design §18 P0-4） | 32768² | 8 | 260 ms | 1.67 s | — | — | 287 MiB |
| 2026-12-2x | P1-6 采样网格化 | 32768² | 8 | 159 ms | 0.88 s | — | — | 287 MiB |
| 2026-12-25 | P1-9 前（网格化后、串行采样） | 8192² | 8 | 150.37 ms | 856.03 / 811.00 ms | 374.94 ms | 829 / 762 | 142.88 MiB |
| 2026-12-25 | P1-9 采样行带并行 | 8192² | 8 | **35.47 ms** | **168.75 / 133.18 ms** | **73.46 ms** | 829 / 762 | 142.88 MiB |
| 2026-12-25 | P1-9 采样行带并行 | 32768² | 8 | **38.95 ms** | **221.52 / 214.68 ms** | **92.88 ms** | 14 / 1529 | 286.69 MiB |
| 2026-12-29 | 回收池 + 借用回读（对照：CPU 视口路径不受影响） | 8192² | 8 | 36.88 ms | 140.81 / 164.43 ms | 75.14 ms | **829 / 762** | **142.88 MiB** |
| 2026-12-30 | 同一 HEAD（`dbb5d6d`）在另一台机器上复跑，只比计数 | 32768² | 8 | 188.77 ms | 702.13 / 722.43 ms | 309.66 ms | **14 / 1529** | **286.69 MiB** |

（P1-9 两轮都是同一份 Release 构建、同一台机器；`tiles_hit/decoded` 与读盘字节完全一致，说明只换了并行度，没换语义。）

2026-12-29 那行是回收池 + 借用回读之后的回归对照：`tiles_hit/decoded`（829/762）与读盘字节（142.88 MiB）跟
P1-9 完全一致，说明 `GetTileImpl` 的拆分与 `Materialize()` 没有改动非 transient 路径的语义；首屏 35.47 → 36.88 ms
（+4%）、均值 73.46 → 75.14 ms（+2.3%）落在同机噪声里（同日 4K 硬件块三条同时偏慢 5~15%，见下节）。

2026-12-30 那行换了一台机器（没有可用 D3D12 Video 的那台），**耗时不可与前几行比**：同一 32K 图上首屏 38.95 →
188.77 ms、均值 92.88 → 309.66 ms、读盘吞吐 237.7 → 115.7 MiB/s 是机器差异。可比的是计数——`14 / 1529`、
`0 missing`、`286.69 MiB`、命中率 0.9% 与基线逐项相同，说明回收池、借用回读、缓存准入三次改动都没有改变 32K 视口
路径上「解哪块、读多少」的行为。

## P1-9：视口采样的目标行并行

8192² tiled BigTIFF（tile 256，源 192 MiB），8 个视口，1920×1080 输出：

| # | zoom | 改前 ms | 改后 ms |
| --- | --- | --- | --- |
| 0 | 1 | 150.37 | 35.47 |
| 1 | 1 | 148.90 | 34.73 |
| 2 | 1 | 150.86 | 34.71 |
| 3 | 1 | 151.65 | 36.25 |
| 4 | 2 | 373.23 | 74.40 |
| 5 | 2 | 357.50 | 70.22 |
| 6 | 4 | 856.03 | 168.75 |
| 7 | 4 | 811.00 | 133.18 |

改前：p50 151.65 / p95 811.00 / max 856.03 ms，均值 374.94 ms，命中率 52.1%，读盘 142.88 MiB。
改后：p50 36.25 / p95 133.18 / max 168.75 ms，均值 73.46 ms，命中率 52.1%，读盘 142.88 MiB。
两轮的 `tiles` 都是 829 hit / 762 decoded / 0 missing，`tiles_decoded` 与读盘字节不变。

32768² tiled BigTIFF（tile 256，源约 3.0 GiB），8 个视口，1920×1080 输出（改后）：

| # | zoom | ms |
| --- | --- | --- |
| 0 | 1 | 38.95 |
| 1 | 1 | 34.41 |
| 2 | 1 | 35.54 |
| 3 | 1 | 34.23 |
| 4 | 2 | 80.81 |
| 5 | 2 | 82.89 |
| 6 | 4 | 221.52 |
| 7 | 4 | 214.68 |

p50 38.95 / p95 214.68 / max 221.52 ms，均值 92.88 ms，14 hit / 1529 decoded，命中率 0.9%，读盘 286.69 MiB（385.8 MiB/s）。
同一轮 `reopen (warm pages)` 457.85 ms 是刚写完 3 GiB 后页缓存已被挤出的冷读，不代表索引构建成本。

解释：改前采样整段跑在调用线程，多核只用于瓦片解码；改后目标行按 `kMinRowsPerBand = 16` 切带、
投回同一个 Session 工作池（本机 8 条带），每条带只写自己那段 `dst`，所以像素与线程数无关。
4× 缩小仍有 ≈215 ms，其中瓦片解码 527 块占一部分，剩余是面积采样的 16 抽头/像素。

## 其他已记录的测量（来自 `docs/design.md` 第 18 节，未在本机重跑）

| 项 | 数字 |
| --- | --- |
| `OPEN`（32768²，3.0 GiB） | 冷 215 ms / 暖 0.20 ms（冷值主要来自刚写完文件的回读） |
| P1-6 采样网格化（4096²，6 视口） | 均值 377.9→215.7 ms，p50 252.6→151.4 ms，4× 627/633→344/350 ms，`tiles_decoded` 恒 226 |
| P1-3 直写宿主缓冲（4096²，6 视口） | p50 150.7→151.3 ms、均值 216.3→220.3 ms（噪声级：删掉的只是一次 ≈8 MB `memcpy`） |
| P1-1 后端接缝重构（4096²，6 视口） | p50 151.2 ms、均值 217.5 ms（重构前后一致） |
| 内存预算封顶（`--budget 24`，4K 图 6 视口） | 预算被抬到 32 MiB，缓存稳定封顶 32.0 MiB，无 OOM，命中率随之下降 |
| HEVC 软解与 ffmpeg 重建（`imageloader_hevc_test`） | 通道平均偏差 0.18、最大 1 |
