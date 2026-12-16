# ImageLoader 插件设计

> 状态：草案（v0.1 实现前）。本文描述契约、数据模型与实现分期；所有结构体均为草案，未实现前可改。

## 1. 目标与非目标

目标：在 ImageViewer 的进程外插件体系内，提供「**打开十亿像素级图源、按视口取块、不整幅解码**」的能力。

- 单文件尺寸不设硬上限，受限于宿主给定的内存预算与文件系统
- 打开路径不读像素，只读文件头与索引；首帧只解码视口覆盖的瓦片
- 输出与 SDK 的 `IVP_FORMAT_*` 对齐，宿主无需为插件准备专用像素布局
- 与 `imagegl-plugin` 平级共存：加载提供像素，GPU 算子消费像素，两者互不依赖

非目标：

- 不做显示、缩放交互、视口裁剪与平滑（宿主 App 责任）
- 不做逐像素处理算子（色调映射、超分、水印等属于 `imagegl-plugin`）
- 不接管普通小图的读写（`ImageViewLib` 的 `ImRead` / `ImWrite` 已够用）
- v1 不追求写入、编辑与无损重新封装

## 2. 数据量测算与设计含义

| 图像尺寸 | 像素数 | RGBA8 | RGB8 | Gray8 |
| --- | --- | --- | --- | --- |
| 16384 × 16384 | 2.68 亿 | 1.07 GB | 0.80 GB | 0.27 GB |
| 32768 × 32768 | 10.7 亿 | 4.29 GB | 3.22 GB | 1.07 GB |
| 50000 × 50000 | 25 亿 | 10.0 GB | 7.5 GB | 2.5 GB |
| 100000 × 100000 | 100 亿 | 40.0 GB | 30.0 GB | 10.0 GB |

设计含义：

1. 整幅缓冲不可能存在。任何接口只要要求「一次调用给完整像素」，在十亿像素上就失效，因此契约必须按块。
2. 64 位偏移是硬要求。单文件可超过 4 GB，BigTIFF 与 DICOM WSI 都依赖 64 位偏移；瓦片偏移表与文件位置统一用 `uint64_t`。
3. 跨进程拷贝成为瓶颈。512×512 RGBA8 一块就是 1 MB，4K 视口一次铺满约 12 块；如果每块都走管道序列化，帧率会被拷贝吃掉，因此大瓦片必须支持共享内存。
4. 解码器是内存分配大户。libtiff / HTJ2K 解码单块时会申请数倍于输出大小的临时缓冲，内存预算必须含可见峰值，不能只算瓦片缓存。

## 3. 运行模型

```text
+-------------------+   帧流 (stdin/stdout)   +----------------+    C ABI     +----------------------+
| ImageViewer 宿主  | <----------------------> | ivplugin-host  | <----------> | imageloader_plugin   |
| 视口/UI/调度      |                          | 沙箱进程       |              | .dll / .so           |
+-------------------+                          +----------------+              +----------------------+
```

- 插件导出且只导出 `ivPluginGetApiV1`；沙箱完成 `HELLO` 握手后逐次转发 `INVOKE`。
- `IvpInvokeRequest` 携带 `opcode`、`config`（`IvpConfigBlob`）、`buffers`（`IvpBuffer[]`，上限 `IVP_MAX_BUFFERS` = 16）与 `timeout_ms`。
- 每次调用的缓冲内存在调用期间有效，插件不得跨调用持有宿主内存；需要留存的数据必须自己分配。
- 一实例一进程：解码器崩溃不会拖死宿主，宿主只需重开实例并重发可见瓦片。
- `plugin.h` 规定同一实例内的调用可以被串行化，所以瓦片级并行必须由插件**内部线程池**提供，不能指望宿主并发调用。

## 4. 契约设计

### 4.1 为何使用 vendor 空间

标准 9 个 opcode（`FORMAT_CONVERT` … `HDR2SDR`）的共性语义是「入参已含完整像素，输出完整像素」，与「按坐标从数据源取一块」毫不相同。把它们当作加载接口会同时污染缓冲约定和错误语义，因此加载能力放在 `IVP_OP_VENDOR_BASE`（`0x10000`）之上。

代价与约束：

- `IVP_CAP_BIT(op)` 展开为 `1u << (op - 1)`，`op >= 0x10000` 时是未定义行为且落到 32 位能力字之外。因此握手只置 `IVP_CAP_VENDOR`（`0x80000000`），具体支持哪些 vendor op 由 `LOAD_INFO` 回报的契约版本与能力位描述。
- 不新增导出符号（否则沙箱会拒绝整个库），不改 `IVP_PLUGIN_ABI_VERSION`。
- vendor opcode 编号与 config `kind` 一旦对外发布就不再重定义；只能追加。

### 4.2 opcode 分配

| opcode | 名称 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- | --- |
| `0x10001` | `IVP_LOAD_PROBE` | `[0]` UTF-8 路径 | `[0]` `IvpLoadSourceDesc` | 只读头与索引，不解像素 |
| `0x10002` | `IVP_LOAD_OPEN` | `[0]` UTF-8 路径 | `[0]` `IvpLoadInstanceDesc` | 建句柄与索引表 |
| `0x10003` | `IVP_LOAD_INFO` | — | `[0]` `IvpLoadInstanceDesc` | 查句柄能力、统计、缓存状态 |
| `0x10004` | `IVP_LOAD_READ_TILE` | 可选 `[0]` | `[0]` 像素 | 可配合 `QUERY_SIZE` 两段式 |
| `0x10005` | `IVP_LOAD_PREFETCH` | — | — | 纯提示，不返回像素 |
| `0x10006` | `IVP_LOAD_CLOSE` | — | — | 释放句柄与缓存 |

配置块的 `kind` 取 `IVP_CONFIG_VENDOR_BASE + n`，与上表一一对应（`PROBE`/`OPEN` 为 `+1`、`+2`，以此类推）。无参 op 可传 `IVP_CONFIG_DEFAULT` 并把参数放进 config 结构体。

### 4.3 草案结构体

路径不上 config：`IvpConfigBlob.data` 在进程内是宿主指针、在线路上是载荷偏移，语义不一致；因此路径统一以 `IVP_ROLE_INPUT` 缓冲传入，`desc.size` 为字节数（不含结尾 `\0`），缓冲内容为 UTF-8。

```c
/* 所有结构体：POD、固定宽度整数、首字段 struct_size、只准追加字段。 */

typedef struct IvpLoadTileRequest
{
    uint32_t struct_size;
    uint32_t handle;        /* OPEN 返回的句柄 */
    uint32_t level;         /* 金字塔层，0 为全分辨率 */
    uint32_t tile_x;
    uint32_t tile_y;
    uint32_t format;        /* 期望输出 IVP_FORMAT_*，UNKNOWN = 按源原样 */
    uint32_t flags;         /* NO_CACHE / DISCARD_SCALE ... 预留 */
    uint32_t max_tile_pixels; /* 局部解码上限，防止边缘块过大 */
} IvpLoadTileRequest;

typedef struct IvpLoadLevelDesc
{
    uint32_t struct_size;
    uint32_t width;         /* 本层像素宽 */
    uint32_t height;
    uint32_t tile_width;    /* 0 = 该层不可分块 */
    uint32_t tile_height;
    uint32_t tiles_x;       /* 网格列/行数 = ceil(width / tile_width) */
    uint32_t tiles_y;
    uint32_t format;        /* 自然输出格式 */
    uint32_t compression;   /* IvpLoadCompression */
} IvpLoadLevelDesc;

typedef struct IvpLoadSourceDesc
{
    uint32_t struct_size;
    uint32_t contract_version; /* vendor 契约版本，首版 1 */
    uint32_t container;        /* IvpLoadContainer */
    uint32_t flags;            /* NATIVE_PYRAMID / SINGLE_BLOCK / MULTI_PAGE ... */
    uint32_t level_count;
    uint32_t reserved;
    uint64_t width;            /* 第 0 层 */
    uint64_t height;
    uint64_t pixel_count;
    /* 后跟 level_count 个 IvpLoadLevelDesc */
} IvpLoadSourceDesc;
```

`IVP_LOAD_OPEN` 之后 `IvpLoadInstanceDesc` 在 `IvpLoadSourceDesc` 之后追加 `handle`、缓存预算、命中率、解码耗时等运行期字段；句柄由插件实例自行管理，宿主只需不跨实例重用。

### 4.4 输出尺寸协商与共享内存

两段式（小 tile、或宿主未启用扩展）：

1. 宿主发 `READ_TILE`，输出缓冲 `desc.flags |= IVP_BUFFER_FLAG_QUERY_SIZE`，插件只填 `width/height/stride/size/format`，不写像素
2. 宿主按回报尺寸分配缓冲，再发一次 `READ_TILE`，插件填像素

直接路径（大 tile，推荐）：

- 宿主侧已声明 `IVP_ACK_FLAG_SHARED_ARENA` 时，输出描述符带 `IVP_BUFFER_FLAG_SHARED`，像素写入共享区，只有描述符走线路
- 解码结果直接落在共享区而不是「先解到内部缓冲再 memcpy」，缓存命中时就是一次同页拷贝

线路载荷上限仍由 `HELLO` 协商（默认 `IVP_DEFAULT_MAX_PAYLOAD` 256 MiB）。单块瓦片必须远小于上限，这也是瓦片尺寸选择的一个约束：边缘块与「不分块的整幅降级」要额外检查 `size`，超过上限就返回 `IVP_STATUS_OUT_OF_MEMORY` 而不是被传输层截断。

## 5. 数据模型与句柄生命周期

```text
Source (每句柄一份)
  ├─ 容器描述：container / bigtiff / 字节序 / 是否金字塔原生
  ├─ 索引：每层每瓦片的文件偏移 + 压缩字节数（懒加载，按需逐段解 IFD）
  ├─ Level[0..n]：width/height/tile_width/tile_height/tiles_x/tiles_y/format
  └─ 缓存：LRU，键 (level, tx, ty)
```

- 句柄：`uint32_t`，插件实例内递增分配，不复用；`CLOSE` 后置失效，错用返回 `IVP_STATUS_NO_INSTANCE`。
- 索引内存：每瓦片约 16–24 B（偏移 + 长度）。100 亿像素 / 512² = 约 3.8 万个瓦片，索引约 0.9 MB，可接受；但网格声明异常（`tiles_x * tiles_y > 2^31`）必须直接拒绝，避免索引幻觉。
- 多页/多级容器（OME-TIFF、SVS）把「页」映射为 `level`，不引入第二套层级概念。

## 6. 探测与打开

### 6.1 `PROBE`

只允许读：文件头 magic、首个 IFD / 目录块、瓦片标签（`TileWidth`/`TileLength`/`TileOffsets`/`TileByteCounts` 的数组长度）。禁止调用任何解码器。

输出 `IvpLoadSourceDesc`。宿主用它决定：是否走本插件、显示哪一层、是否提示「该文件无法分块」。

### 6.2 `OPEN` 与索引策略

- 只读映射（Windows `CreateFileMapping` / POSIX `mmap`）整个文件，不做预读；这也是插件要求「只读」权限的原因
- 不要一次解析全部 `TileOffsets`：3.8 万项的数组按需分段读取，首次取某层索引时顺序扫描该数组一次并缓存
- 打开失败一律给出可诊断的 `error_text`（含容器类型与失败标签名），不要只回 `IVP_STATUS_IO_ERROR`

### 6.3 不可分块输入的降级

对 baseline JPEG、PNG、单条带 TIFF 这类必须整幅解码的输入：

- `PROBE` 置 `SINGLE_BLOCK` 标志并回报 `tile_width = 0`
- `READ_TILE` 只在 `level = 0` 且 `tx = ty = 0` 时接受，返回整幅；插件在解码前检查像素数与内存预算，超过上限直接 `IVP_STATUS_OUT_OF_MEMORY` 并提示先转瓦片金字塔
- 这是兼容路径，不是主路径：设计上不允许宿主依赖它做缩放浏览

## 7. 瓦片解码管线

单次 `READ_TILE`：

1. 校验句柄、层号、网格坐标；计算实际像素范围（边缘块宽高可能小于 `tile_width`）
2. 查缓存，命中则拷出并返回
3. 取瓦片字节区间（偏移 + 长度），边界校验针对文件大小
4. 解码：按压缩类型分发（JPEG → libjpeg-turbo；Deflate/LZW → libtiff / zlib；HTJ2K → openjpeg 或 kakadu 替代；未压缩 → 直接视图）
5. 像素规整：通道序/位深/色彩空间统一到请求的 `IVP_FORMAT_*`，`stride` 按宿主给的值填充
6. 写入输出缓冲（或共享区），按需插入缓存，更新统计

边界细节：边缘瓦片必须输出真实宽高，不用黑边补齐，否则宿主的视口拼接会出现错位；需要补齐时由宿主自己处理。

## 8. 缓存与内存预算

- 键：`(level, tile_x, tile_y)`；值：紧凑像素缓冲 + 格式/stride/宽高
- 策略：LRU，按字节计，默认预算 512 MB（可由 `OPEN`/`INFO` 的 config 覆盖），单瓦片超过预算 1/8 时不入缓存（避免一块挤掉整层）
- 不计入缓存的内存：文件映射（由页缓存管理）、解码器临时缓冲（按「预算 × 1.5」估算峰值并对外声明）
- `INFO` 回报：命中率、命中/未命中计数、当前占用、最近一次解码耗时
- 一致性：图源按只读打开，不做文件变更失效；文件被外部改写属于未定义行为

## 9. 线程模型、预取与取消

- 插件实例内持一个线程池，线程数 `clamp(hardware_concurrency() - 1, 1, 8)`；`READ_TILE` 一次只解一块，但 `PREFETCH` 可一次投递多块
- `PREFETCH` 搭载 `(level, tx, ty)` 列表 + 视口方向提示，队列按「离当前视口近的优先」，队列总字节上限 = 缓存预算的 1/4
- 取消：`cancel(instance, request_id)` 置标志；解码循环在瓦片边界检查；已入缓存的结果不丢弃（不影响正确性）
- 主线程（`invoke` 所在线程）不做重活：命中直接拷出，未命中则等待自己的工作项完成，其余并行度留给预取

## 10. 错误、降级与诊断

| 情形 | 状态码 | 附加信息 |
| --- | --- | --- |
| 路径不存在 / 无读权限 | `IVP_STATUS_IO_ERROR` | 路径 + errno/GetLastError |
| 容器不识别 | `IVP_STATUS_UNSUPPORTED` | 已识别的 magic 列表尾部 |
| 坐标/层越界 | `IVP_STATUS_INVALID_ARGUMENT` | 合法范围 |
| 单块超过预算或载荷上限 | `IVP_STATUS_OUT_OF_MEMORY` | 需要字节数 vs 可用预算 |
| 瓦片损坏 | `IVP_STATUS_PLUGIN_ERROR` | 瓦片坐标 + 解码器错误串 |
| 宿主取消 | `IVP_STATUS_CANCELLED` | — |
| 未实现的可选 op | `IVP_STATUS_UNSUPPORTED` | 建议的最低契约版本 |

原则：错误必须可定位到「哪个句柄、哪层、哪块」；`error_text` 长度受 `IVP_MAX_ERROR_TEXT`（256 B）限制，超长信息截断但保留坐标前缀。损坏单块不升级为失败整个视口：宿主应允许局部空白并继续。

## 11. 安全与不可信输入

- 所有偏移/长度先与文件大小、映射长度比较；`offset + size` 用 64 位无符号运算并检查溢出
- 网格上限：`tiles_x * tiles_y <= 2^31`，单层像素数 `<= 2^40`（超出即声明不支持）
- 声明解压后字节数（BigTIFF 的 uncompressed size 标签）必须与 `tile_width * tile_height * channels * bytes_per_channel` 一致或更小，否则拒绝
- 解码器分配上限与缓存预算分开统计，避免单块撑爆；禁止无上限重试
- 插件不写盘（暂不持久化金字塔），不给宿主文件句柄

## 12. 格式支持矩阵

| 容器 | 原生分块 | 原生金字塔 | 阶段 |
| --- | --- | --- | --- |
| BigTIFF（tiled） | 是 | 视源而定 | v0.1 |
| TIFF（stripped） | 否 | 否 | v0.2（按行带解码 + 自建层）|
| SVS / Aperio | 是 | 是 | v0.2 |
| OME-TIFF | 是 | 是 | v0.2 |
| DICOM WSI（JPEG / HTJ2K） | 是 | 是 | v0.3 |
| JPEG / PNG / WebP | 否 | 否 | 降级路径（整幅，受限）|
| JPEG XL（tiled） | 是 | 可选 | 待评估 |
| HEIF grid | 是 | 可选 | 待评估 |

## 13. 性能目标

| 指标 | 目标 | 度量方式 |
| --- | --- | --- |
| 冷启动首屏（4K 视口，~12 块 512²） | ≤ 120 ms | 从 `OPEN` 返回到最后一块回传 |
| 缓存命中交付 | ≤ 3 ms/块（1 MB） | 走共享内存路径 |
| 层切换（LOD） | ≤ 200 ms | 切到小一层后的首帧 |
| 单块 JPEG 解码吞吐 | ≥ 100 Mpx/s 输出（单线程，4 核可用时线性到 3×） | bench |
| 常驻内存 | ≤ 缓存预算 + 32 MB | 峰值采样 |
| 索引建立 | ≤ 50 ms/层（3.8 万瓦片） | 首次 `READ_TILE` 前完成 |

## 14. 与宿主侧的待定项

1. **发现机制**：宿主怎么知道某文件应该走 loader 插件？倾向于「`PROBE` 成功即可用」，但需要 `ImageViewLib` 提供不解码像素的能力查询（`ImProbe` 目前只给宽高格式），或宿主按扩展名 + magic 试探后调 `PROBE`。
2. **契约归属**：loader 语义目前放 vendor 空间。如果宿主长期依赖，需要评估是否上收进 SDK 成为 typed loader 接口；那意味着新 tag 与 `IVP_PLUGIN_ABI_VERSION` 讨论，不在本项目单方决定。
3. **金字塔持久化**：是否允许插件写 `.ivptile` 旁路缓存（会改变「插件不写盘」约束），需要宿主侧的缓存目录约定。
4. **内存预算来源**：倾向宿主按可用物理内存下发，插件只做上限保护。
5. **色彩管理**：ICC 与色彩空间转换放在 loader 还是当作 `imagegl-plugin` 的算子，需要和宿主显示路径一起定。

## 15. 分期与验收

| 阶段 | 范围 | 验收 |
| --- | --- | --- |
| v0.1 | `PROBE` / `OPEN` / `INFO` / `READ_TILE` / `CLOSE`；BigTIFF tiled；单线程；无缓存 | 32K×32K 测试图，宿主能随机取任意块，像素与参考解码逐块一致 |
| v0.2 | LRU 缓存、`QUERY_SIZE`、共享内存、多线程、`PREFETCH` | 首屏与命中指标达标；内存峰值在预算内 |
| v0.3 | 自建金字塔（stripped TIFF、JPEG/PNG 转换）、SVS / OME-TIFF / DICOM WSI | 十亿像素 SVS 可流畅缩放 |
| v0.4 | 更多容器、统计与调优、异步预取策略 | 指标回归与长时稳定性（连续滚动 30 min 不涨内存）|

## 16. 目录与构建规划

```text
src/loader_plugin_entry.cpp   ivPluginGetApiV1 + opcode 分发 + 版本校验
src/source.cpp/.h             容器探测、索引、句柄表
src/tile_decoder.cpp/.h       单块解码与像素规整
src/tile_cache.cpp/.h         LRU 缓存与统计
src/thread_pool.cpp/.h        解码与预取线程池
include/imagoloader/          插件内部接口（非契约）
third_party/image-plugin-sdk  SDK 子模块，pin 到 sdk-v1.1.0
```

构建约束（与 `imagegl-plugin` 保持一致）：C++17、CMake ≥ 3.16、MSVC 使用静态 CRT `/MT`、`/utf-8 /W3`；子模块未检出时在 configure 阶段用 `FATAL_ERROR` 明确提示 `git submodule update --init --recursive`，不要留到链接期报缺符号。
