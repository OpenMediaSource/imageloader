# ImageLoader 插件设计

> 状态：草案 v0.3（契约已上收到 SDK，硬件解码、视口渲染与格式解码方案不变）。本文描述契约、数据模型与实现分期；4.2–4.3 的 opcode、config kind、结构体与枚举已发布为 SDK 的 `include/imageloader/loader_contract.h`（`IVP_LOAD_CONTRACT_VERSION 4`，其中 4 把 `IvpLoadViewInfo` 的空闲 dword 定成 `decode_us`），本文与 SDK 头不一致时以 SDK 为准，本文只保留设计意图与实现分期。

## 1. 目标与非目标

目标：在 ImageViewer 的进程外插件体系内，提供「**打开十亿像素级图源、硬件加速解码、按视口采样并只传输显示所需像素**」的能力。

- 单文件尺寸不设硬上限，受限于宿主给定的内存/显存预算与文件系统
- 打开路径不读像素，只读文件头与索引；首帧只解码视口覆盖的瓦片
- 对常见分块大图格式优先使用硬件解码，硬件不可用或单块不满足条件时逐块回退 CPU
- 查看时由插件完成金字塔选层、视口采样、缩放与必要的色彩/格式转换，只向宿主传输目标显示尺寸的像素
- 放大查看时只采样并传输当前视口对应的源像素，不读取整个高分辨率层
- 输出与 SDK 的 `IVP_FORMAT_*` 对齐，宿主无需为插件准备专用像素布局
- 与 `imagegl-plugin` 平级共存：加载器提供解码与视口几何采样，增强算子消费像素，两者互不依赖

非目标：

- 不做 UI 手势、窗口管理与显示合成（宿主 App 责任）
- 不做超分、降噪、锐化、色调映射等增强算子（`imagegl-plugin` 责任）
- 不接管普通小图的日常读写（`ImageViewLib` 的 `ImRead` / `ImWrite` 已覆盖）
- v1 不追求写入、编辑与无损重新封装
- 首版不持久化自建金字塔；需要时由宿主触发或后续版本提供

能力边界补充：

- 加载器负责「为显示服务的几何采样」：选层、裁剪、滤波、缩放、旋转/翻转、色彩空间到输出格式的必要转换。
- 宿主负责「交互与窗口」：把鼠标/触控手势换算成源图坐标视口与目标显示尺寸，取消过期请求，并显示返回的视口图像。
- `imagegl-plugin` 负责「显示质量增强」：Anime4K 超分、后处理、HDR/SDR 等；放大超过 1:1 时宿主可以选择让加载器返回 1:1 源像素再交给增强插件。

## 2. 数据量测算与设计含义

| 图像尺寸 | 像素数 | RGBA8 | RGB8 | Gray8 |
| --- | --- | --- | --- | --- |
| 16384 × 16384 | 2.68 亿 | 1.07 GB | 0.80 GB | 0.27 GB |
| 32768 × 32768 | 10.7 亿 | 4.29 GB | 3.22 GB | 1.07 GB |
| 50000 × 50000 | 25 亿 | 10.0 GB | 7.5 GB | 2.5 GB |
| 100000 × 100000 | 100 亿 | 40.0 GB | 30.0 GB | 10.0 GB |

视口输出量（与源图尺寸无关）：

| 显示视口 | 像素数 | RGBA8 单帧传输量 |
| --- | --- | --- |
| 1920 × 1080 | 2.07 百万 | 8.3 MB |
| 3840 × 2160 | 8.29 百万 | 33.2 MB |
| 7680 × 4320 | 33.2 百万 | 132.7 MB |

设计含义：

1. 整幅缓冲不可能存在。任何接口只要要求「一次调用给完整像素」，在十亿像素上就失效，因此契约必须按块，视口输出也必须按显示尺寸。
2. 64 位偏移是硬要求。单文件可超过 4 GB，BigTIFF 与 DICOM WSI 都依赖 64 位偏移；瓦片偏移表与文件位置统一用 `uint64_t`。
3. 跨进程拷贝成为瓶颈。512×512 RGBA8 一块就是 1 MB，4K 视口一次铺满约 12 块；如果每块都走管道序列化，帧率会被拷贝吃掉，因此最终视口必须支持共享内存。
4. 传输量的优化关键是「先采样再传输」。100 亿像素源图输出到 4K 视口，像素数减少约 1200 倍；缩放、滤波必须在插件内完成，不能把源分辨率瓦片整块传给宿主再缩放。
5. 解码器是内存分配大户。libtiff / HTJ2K 解码单块时会申请数倍于输出大小的临时缓冲；硬件解码还会占用显存 surface、解码器工作队列和回读 staging，内存预算必须同时覆盖 CPU 与 GPU 峰值。
6. 硬件解码能力受 codec、profile、位深、色度与最大 surface 尺寸约束，不能假设所有 tile 都能走硬件。后端选择必须逐块可判定、逐块可回退。

## 3. 运行模型

```text
+-------------------+   帧流 (stdin/stdout)   +----------------+    C ABI     +--------------------------------------+
| ImageViewer 宿主  | <----------------------> | ivplugin-host  | <----------> | imageloader_plugin                   |
| 视口/UI/手势/显示 |                          | 沙箱进程       |              | 索引 -> 解码后端 -> GPU 视口渲染      |
|                   |                          |                |              |          -> 缓存 -> 共享内存输出      |
+-------------------+                          +----------------+              +--------------------------------------+
```

- 插件导出且只导出 `ivPluginGetApiV1`；沙箱完成 `HELLO` 握手后逐次转发 `INVOKE`。
- `IvpInvokeRequest` 携带 `opcode`、`config`（`IvpConfigBlob`）、`buffers`（`IvpBuffer[]`，上限 `IVP_MAX_BUFFERS` = 16）与 `timeout_ms`。
- 每次调用的缓冲内存在调用期间有效，插件不得跨调用持有宿主内存；需要留存的数据必须自己分配。
- 一实例一进程：解码器崩溃不会拖死宿主，宿主只需重开实例并重发可见视口。
- `plugin.h` 规定同一实例内的调用可以被串行化，所以瓦片级并行必须由插件**内部线程池**提供，不能指望宿主并发调用。
- 插件在沙箱内持有自己的无界面 GPU 设备，不依赖宿主或 `imagegl-plugin` 的图形上下文。Windows 首版以 D3D12 为唯一硬件后端，可选接入 NVDEC/NVJPEG；其他平台先保留后端抽象与 CPU 路径。
- GPU 纹理不跨进程共享：硬件解码得到的 surface 在插件进程内完成采样、合成与格式转换，只有最终视口图像经 staging 回读到共享内存，再交给宿主。未来如需跨进程 GPU 纹理共享，需要单独的契约扩展。
- 实例内资源（GPU 设备、纹理缓存、解码工作队列）在 `destroy` 时统一释放；设备丢失时标记硬件后端不可用并回退 CPU。

## 4. 契约设计

### 4.1 为何使用 vendor 空间

标准 9 个 opcode（`FORMAT_CONVERT` … `HDR2SDR`）的共性语义是「入参已含完整像素，输出完整像素」，与「按坐标从数据源取一块」及「按视口采样合成」毫不相同。把它们当作加载接口会同时污染缓冲约定和错误语义，因此加载能力放在 `IVP_OP_VENDOR_BASE`（`0x10000`）之上。

代价与约束：

- `IVP_CAP_BIT(op)` 展开为 `1u << (op - 1)`，`op >= 0x10000` 时是未定义行为且落到 32 位能力字之外。因此握手只置 `IVP_CAP_VENDOR`（`0x80000000`），具体支持哪些 vendor op 由 `LOAD_INFO` 回报的契约版本与能力位描述。
- 不新增导出符号（否则沙箱会拒绝整个库），不改 `IVP_PLUGIN_ABI_VERSION`。
- vendor opcode 编号与 config `kind` 一旦对外发布就不再重定义；只能追加。新增 opcode 通过 `contract_version` 递增通告。

### 4.2 opcode 分配

| opcode | 名称 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- | --- |
| `0x10001` | `IVP_LOAD_PROBE` | `[0]` UTF-8 路径 | `[0]` `IvpLoadSourceDesc` | 只读头与索引，不解像素 |
| `0x10002` | `IVP_LOAD_OPEN` | `[0]` UTF-8 路径 | `[0]` `IvpLoadInstanceDesc` | 建句柄、索引表与解码后端 |
| `0x10003` | `IVP_LOAD_INFO` | — | `[0]` `IvpLoadInstanceDesc` | 查句柄能力、后端、统计、缓存状态 |
| `0x10004` | `IVP_LOAD_READ_TILE` | 可选 `[0]` | `[0]` 像素 | 原始瓦片，可配合 `QUERY_SIZE`；保留用于测试/回退 |
| `0x10005` | `IVP_LOAD_PREFETCH` | config 列表 | — | 纯提示，不返回像素 |
| `0x10006` | `IVP_LOAD_CLOSE` | — | — | 释放句柄、GPU 资源与缓存 |
| `0x10007` | `IVP_LOAD_READ_VIEW` | config `IvpLoadViewRequest` | `[0]` 视口像素，`[1]` 可选 `IvpLoadViewInfo` | 选层、采样、缩放并返回单张目标尺寸视口图 |

配置块的 `kind` 取 `IVP_CONFIG_VENDOR_BASE + n`，与上表一一对应（`PROBE`/`OPEN` 为 `+1`、`+2`，以此类推）。`READ_VIEW` 使用 `IVP_CONFIG_VENDOR_BASE + 7`；无参 op 可传 `IVP_CONFIG_DEFAULT` 并把参数放进 config 结构体。

`contract_version` 首版为 1，本方案为 2（新增 `READ_VIEW`、硬件后端回报与视口元数据）。只追加字段与 opcode；旧宿主不调用 `READ_VIEW` 时仍可只走 `READ_TILE`。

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
    uint32_t compression;   /* IvpLoadCodec，见 13.1 */
    uint32_t codec_profile; /* JPEG baseline/progressive、J2K、HTJ2K、AV1、HEVC 等 */
    uint32_t flags;         /* HARDWARE_CANDIDATE / NATIVE_PYRAMID / RESOLUTION_LEVELS /
                               GRID / NO_RANDOM_ACCESS / PREVIEW_AVAILABLE ... */
} IvpLoadLevelDesc;

typedef struct IvpLoadSourceDesc
{
    uint32_t struct_size;
    uint32_t contract_version; /* vendor 契约版本，本方案为 2 */
    uint32_t container;        /* IvpLoadContainer */
    uint32_t flags;            /* NATIVE_PYRAMID / SINGLE_BLOCK / MULTI_PAGE /
                                  GRID / NO_RANDOM_ACCESS / PREVIEW_AVAILABLE ... */
    uint32_t level_count;
    uint32_t reserved;
    uint64_t width;            /* 第 0 层 */
    uint64_t height;
    uint64_t pixel_count;
    /* 后跟 level_count 个 IvpLoadLevelDesc */
} IvpLoadSourceDesc;
```

视口请求与元数据：

```c
/* 视口坐标系：源图为 level 0 像素坐标，左上角原点，x 向右、y 向下；
   像素中心位于 (x+0.5, y+0.5)。使用 double 以支持 100k×100k 级图像上的
   缩小与亚像素平移；非有限值、负宽高直接拒绝。 */

enum
{
    IVP_LOAD_FILTER_AUTO = 0,
    IVP_LOAD_FILTER_NEAREST = 1,   /* DRAFT / 1:1 快速路径 */
    IVP_LOAD_FILTER_BILINEAR = 2,
    IVP_LOAD_FILTER_BICUBIC = 3,
    IVP_LOAD_FILTER_AREA = 4,      /* 缩小优先，抗混叠 */
    IVP_LOAD_FILTER_LANCZOS3 = 5   /* HIGH 质量 */
};

enum
{
    IVP_LOAD_QUALITY_DRAFT = 0,    /* 手势中：尽快返回可用画面 */
    IVP_LOAD_QUALITY_NORMAL = 1,
    IVP_LOAD_QUALITY_HIGH = 2
};

enum
{
    IVP_LOAD_BACKEND_AUTO = 0,
    IVP_LOAD_BACKEND_HARDWARE = 1,
    IVP_LOAD_BACKEND_GPU_COMPUTE = 2,
    IVP_LOAD_BACKEND_CPU = 3
};

enum
{
    IVP_LOAD_VIEW_ALLOW_PARTIAL = 0x1,  /* 允许缺失瓦片区域留空并置 PARTIAL */
    IVP_LOAD_VIEW_ALLOW_UPSCALE = 0x2,  /* 缩放比 > 1 时允许插件上采样到 dst 尺寸 */
    IVP_LOAD_VIEW_NATIVE_CROP = 0x4,    /* 放大时返回 1:1 源像素，由宿主/imagegl 做显示放大 */
    IVP_LOAD_VIEW_FLIP_X = 0x8,
    IVP_LOAD_VIEW_FLIP_Y = 0x10,
    IVP_LOAD_VIEW_NO_CACHE = 0x20
};

typedef struct IvpLoadViewRequest
{
    uint32_t struct_size;
    uint32_t handle;
    uint64_t view_id;          /* 宿主手势代次；过期工作可被取消/丢弃 */
    double src_x;              /* 视口左上角（level 0 像素坐标） */
    double src_y;
    double src_width;          /* 视口在源图上的宽高（像素，可为小数） */
    double src_height;
    uint32_t dst_width;        /* 目标显示视口宽高（像素） */
    uint32_t dst_height;
    uint32_t format;           /* 期望输出 IVP_FORMAT_*；UNKNOWN = 插件选显示友好格式 */
    uint32_t rotation;         /* 0/90/180/270，顺时针，绕视口中心 */
    uint32_t filter;           /* IvpLoadFilter */
    uint32_t quality;          /* IvpLoadQuality */
    uint32_t flags;            /* IvpLoadViewFlags */
    uint32_t preferred_backend;/* IvpLoadBackend */
    uint32_t color_space;      /* 0 = 默认/sRGB，见色彩管理待定项 */
    uint32_t reserved;
} IvpLoadViewRequest;

typedef struct IvpLoadViewInfo
{
    uint32_t struct_size;
    uint32_t level;            /* 实际主用层 */
    uint32_t flags;            /* PARTIAL / UPSCALED / LOD_BLEND / HW_FALLBACK / OUT_OF_BOUNDS /
                                  APPROXIMATE / NEEDS_PRETILE / PREPROCESSED ... */
    uint32_t quality_achieved; /* 实际质量档；APPROXIMATE 时如实回填 */
    uint64_t source_bytes;     /* 本次读取的压缩数据字节数 */
    uint64_t tiles_hit;
    uint64_t tiles_decoded;
    uint64_t tiles_missing;
    uint32_t elapsed_us;
    uint32_t reserved;
} IvpLoadViewInfo;
```

`IVP_LOAD_OPEN` 之后 `IvpLoadInstanceDesc` 在 `IvpLoadSourceDesc` 之后追加 `handle`、契约版本、能力位（视口渲染、共享输出、硬件后端列表）、当前硬件后端与启用状态、CPU/显存预算、缓存占用与命中率、硬件回退计数、最近一次解码/视口耗时等运行期字段；句柄由插件实例自行管理，宿主只需不跨实例重用。字段只追加，旧宿主按 `struct_size` 截断读取。

`READ_VIEW` 的 buffer 约定：

- `config`：`IvpLoadViewRequest`。
- `[0]` 输出：目标尺寸视口像素；`desc.format/width/height/stride/size` 由插件回填。`NATIVE_CROP` 且放大比 > 1 时，输出为 1:1 源像素裁剪，`width/height` 以实际返回为准。
- `[1]` 可选输出：`IvpLoadViewInfo`（`IVP_FORMAT_BYTES`），宿主传空/不传则插件跳过元数据写入。

### 4.4 输出尺寸协商与共享内存

两段式（小输出、或宿主未启用扩展）：

1. 宿主发 `READ_VIEW`（或 `READ_TILE`），输出缓冲 `desc.flags |= IVP_BUFFER_FLAG_QUERY_SIZE`，插件只填 `width/height/stride/size/format`（以及 `NATIVE_CROP` 时的实际尺寸），不写像素
2. 宿主按回报尺寸分配缓冲，再发一次请求，插件写像素

探测是只读的：带 `QUERY_SIZE` 的请求不解码、不写像素、也不改会话状态——`READ_VIEW` 的探测不动手势代次（`view_id`），也不套用 `preferred_backend`。否则宿主先探一个新 `view_id` 的尺寸、再按旧 `view_id` 发真渲染时，会把自己的渲染判成过期，拿回一整帧 `PARTIAL`。

已实现的探测入口：`PROBE`/`INFO`/`READ_TILE`（含 `[0]` 输出）与 `READ_VIEW`（同时把可选的 `[1]` 元数据缓冲尺寸填成 `sizeof(IvpLoadViewInfo)`）；`SET_BUDGET`/`PREFETCH`/`CLOSE` 没有输出缓冲，不涉及。

直接路径（推荐用于视口输出）：

- 宿主侧已声明 `IVP_ACK_FLAG_SHARED_ARENA` 时，输出描述符带 `IVP_BUFFER_FLAG_SHARED`，像素写入共享区，只有描述符与元数据走线路
- `READ_VIEW` 先在插件内部 GPU 渲染目标完成合成与回读，再写入共享区；缓存命中与合成阶段都在 GPU，避免逐瓦片回读
- 宿主可提供双缓冲槽位，插件在当前请求返回前完成 fence 等待，保证宿主看到完整帧；是否交换缓冲由宿主控制
- 线路载荷上限仍由 `HELLO` 协商（默认 `IVP_DEFAULT_MAX_PAYLOAD` 256 MiB）。视口输出大小必须检查 `dst_width * dst_height * bytes_per_pixel` 与缓冲容量，超过即返回 `IVP_STATUS_OUT_OF_MEMORY`，不被传输层截断

`READ_TILE` 保持原有直接路径；其硬件解码结果需要回读到 CPU 缓冲时，按共享内存或普通输出缓冲返回。

## 5. 数据模型与句柄生命周期

```text
Source (每句柄一份)
  ├─ 容器描述：container / bigtiff / 字节序 / 是否金字塔原生
  ├─ 索引：每层每瓦片的文件偏移 + 压缩字节数（懒加载，按需逐段解 IFD）
  ├─ Level[0..n]：width/height/tile_width/tile_height/tiles_x/tiles_y/codec/profile
  ├─ 解码后端：实例级后端列表 + 每层/每瓦片的实际后端选择结果
  └─ 缓存：
       ├─ GPU 解码纹理 LRU，键 (level, tx, ty, texture_format)
       ├─ CPU 原始瓦片/回读 LRU，键 (level, tx, ty, output_format)
       └─ 共享输出槽位与 staging/回读池（由宿主与插件共同约定）
```

- 句柄：`uint32_t`，插件实例内递增分配，不复用；`CLOSE` 后置失效，错用返回 `IVP_STATUS_NO_INSTANCE`。
- 索引内存：每瓦片约 16–24 B（偏移 + 长度）。100 亿像素 / 512² = 约 3.8 万个瓦片，索引约 0.9 MB，可接受；但网格声明异常（`tiles_x * tiles_y > 2^31`）必须直接拒绝，避免索引幻觉。
- 多页/多级容器（OME-TIFF、SVS）把「页」映射为 `level`，不引入第二套层级概念。
- 每个句柄记录当前 `view_id` 与最近视口，用于请求合并、过期取消与预取；`view_id` 由宿主分配，插件只做单调比较与取消，不跨实例复用。
- 解码后端选择结果按 `(codec, profile, bit_depth, chroma, tile 尺寸)` 缓存，避免每块重复探测；设备丢失或硬件后端被禁用时清空该缓存并整体回退 CPU。

## 6. 探测与打开

### 6.1 `PROBE`

只允许读：文件头 magic、容器索引、分块/网格描述与每层 codec/profile，包括 BigTIFF IFD/Tile 标签、JP2 box 与 codestream 头、JPEG XL 基础信息、ISOBMFF `meta`/`iloc`/grid 描述。禁止调用任何解码器、禁止初始化 GPU。

输出 `IvpLoadSourceDesc`，每层通过 `IvpLoadLevelDesc` 回报 codec、tile/网格布局以及 `NATIVE_PYRAMID`、`RESOLUTION_LEVELS`、`GRID`、`NO_RANDOM_ACCESS`、`PREVIEW_AVAILABLE` 等能力标志。宿主用它决定：是否走本插件、显示哪一层、是否需要预处理为瓦片金字塔，以及是否提示「该文件无法分块」。

### 6.2 `OPEN` 与索引策略

- 只读映射（Windows `CreateFileMapping` / POSIX `mmap`）整个文件，不做预读；这也是插件要求「只读」权限的原因
- 不要一次解析全部 `TileOffsets`：3.8 万项的数组按需分段读取，首次取某层索引时顺序扫描该数组一次并缓存
- 解码后端可延迟初始化：`OPEN` 先建立 CPU 能力；首次 `READ_VIEW` 或 `READ_TILE` 且文件存在硬件候选 codec（如 JPEG baseline）时再尝试创建 GPU 设备，失败不阻塞打开，只记录 `hw_fallback` 状态
- 打开失败一律给出可诊断的 `error_text`（含容器类型与失败标签名），不要只回 `IVP_STATUS_IO_ERROR`

### 6.3 不可分块输入的降级

对 baseline JPEG、PNG、单条带 TIFF 这类必须整幅解码的输入：

- `PROBE` 置 `SINGLE_BLOCK` 标志并回报 `tile_width = 0`
- `READ_TILE` 只在 `level = 0` 且 `tx = ty = 0` 时接受，返回整幅；插件在解码前检查像素数与内存预算，超过上限直接 `IVP_STATUS_OUT_OF_MEMORY` 并提示先转瓦片金字塔
- `READ_VIEW` 的降级分档：
  - `DRAFT`：允许整幅在预算内解码一次并缓存，或对支持缩放解码的 codec 按目标尺寸解码；不得超出单实例内存/显存上限
  - `NORMAL` / `HIGH`：若整幅超出预算或硬件 surface 上限，返回 `IVP_STATUS_OUT_OF_MEMORY` / `IVP_STATUS_UNSUPPORTED` 并给出「需转瓦片金字塔」的诊断，不静默退化为全图解码
- 这是兼容路径，不是主路径：设计上不允许宿主依赖它做十亿像素缩放浏览

## 7. 瓦片解码管线

单次 `READ_TILE`：

1. 校验句柄、层号、网格坐标；计算实际像素范围（边缘块宽高可能小于 `tile_width`）
2. 查缓存，命中则拷出并返回
3. 取瓦片字节区间（偏移 + 长度），边界校验针对文件大小
4. 选择解码后端并按需解码（见 7.1）
5. 像素规整：通道序/位深/色彩空间统一到请求的 `IVP_FORMAT_*`，`stride` 按宿主给的值填充
6. 写入输出缓冲（或共享区），按需插入缓存，更新统计

边界细节：边缘瓦片必须输出真实宽高，不用黑边补齐，否则宿主的视口拼接会出现错位；需要补齐时由宿主自己处理。

### 7.1 解码后端选择

```text
tile codec/profile/位深/色度/尺寸
        │
        ├─ 硬件固定功能可用（Windows D3D12 Video；可选 NVJPEG/NVDEC）→ 硬件解码
        │        └─ 失败 / 设备丢失 / 超尺寸 → 标记该格式回退 CPU，重试当前块
        ├─ GPU Compute 可用（后续版本，如 J2K/HTJ2K）→ GPU Compute
        └─ 其他 → CPU 解码器
```

- 选择依据：codec、profile、位深、色度采样、最大 surface 宽高、对齐要求、驱动能力，以及请求的 tile 实际尺寸；同一文件不同层/不同块可以有不同后端。
- 硬件路径只负责熵解码/反变换/反量化，输出通常是 GPU surface（NV12/P010/YUV420 等）。色彩转换、通道序、格式转换、ICC/传递函数处理在 GPU shader 阶段完成，避免逐瓦片 GPU→CPU→GPU 往返。
- 硬件解码器的 surface pool 必须有界；单块超过驱动最大 surface 尺寸、profile 不支持或显存预算不足时直接走 CPU，不做无上限重试。
- 回退粒度是瓦片；一次硬件失败不升级为整个视口失败，但连续失败达到阈值后本句柄对应 codec 禁用硬件路径并记录诊断。
- 实现（P1-1 已落地）：接缝在 `src/decode/decoder_backend.h` 的 `IDecodeBackend`，分两条能力轴——`SupportsBytes/DecodeBytes` 处理压缩字节流（none/PackBits/LZW/Deflate，predictor 与 planar 交错仍留在适配器），`SupportsPixels/DecodePixels` 处理直接产出像素的 codec（当前只有 JPEG + JPEGTables）。`src/decode/backend_select.*` 的 `BackendSet` 按注册序持有后端（CPU 先注册，故恒为最后兜底），`Ordered()` 把请求首选后端提前，逐候选尝试，非 CPU 后端“声称支持却失败”才计回退；`src/decode/decoder_cpu.*` 是既有 CPU 解码的包装。`format_tiff` 只负责定位压缩块，不再直接调解码器。

### 7.2 Windows 硬件解码范围（首版）

- **唯一硬件后端**：D3D12 Video（`IMAGELOADER_WITH_D3D12`，默认 OFF、非 Windows `FATAL_ERROR`）。按既定口径本项目只支持 D3D12，D3D11 路径已在 N-11c 物理删除（见 §7.2.3）
- **两段式落地**：先按驱动真实 profile 判定每个块能不能解（§7.2.1），再在同一条 `DecodeBackend` 接缝后面做真实提交（decoder/heap/命令列表/围栏/回读，§7.2.2）
- **可选**：NVDEC / NVJPEG 作为 NVIDIA 显卡的第二硬件后端（位于 D3D12 之后或按探测优先级选择），不进入最小验收路径
- **后续**：HEVC/AV1 仅在容器封装为可分块帧（如 AVIF/HEIF grid）时接入，按 13.5 方案逐 cell 解码；以运行期探测为准，不作为 v0.2/v0.3 依赖
- Linux VA-API、macOS VideoToolbox 仅保留抽象层与接口位置，首版实际走 CPU

#### 7.2.1 实测订正：D3D 没有 JPEG profile

本条原写“D3D11VA 的 JPEG baseline 解码”，在 API 层面不成立，落地时按实测改写：

- `d3d11.h` 的 `D3D11_DECODER_PROFILE_*` 全集只含 MPEG1/2、H264、VC1、WMV9、MPEG4PT2、HEVC、VP8/9、AV1，**没有任何 JPEG/MJPEG 项**；`dxva.h`、`dxva2sw.h`、`d3d12video.h` 同样没有。实机枚举（Intel HD Graphics 530，x64）得到的 35 个 profile 也全在上述系列内。
- 结论：JPEG 的硬件解码走不到 D3D 视频解码接口，D3D12 后端只能覆盖 HEVC/AV1（对应将来的 HEIF/AVIF grid）。在这些容器接上之前，D3D12 后端注册但不对任何 codec 声称能力，JPEG 一直由 CPU 兜底——这正是 §7.1“不可用即回退”的语义。
- 若后续要让 JPEG 真正走硬件，只剩两条路：Intel oneVPL/MSDK 直连（第三方库，`libvpl` MIT，但不是 D3D）、或自研 GPU compute shader JPEG 熵解码（工作量大，且低端 GPU 未必快过 CPU）。二者都需要单独立项，不进 P1。
- 能力判定落地：`src/gpu_context.*` 进程内建一个无界面 `ID3D12Device`（`D3D_FEATURE_LEVEL_11_0`，`QueryInterface` 取 `ID3D12VideoDevice`，不借用宿主设备、不开调试层），对外提供 adapter 名称/vendor/device id、`HasProfile(codec)`（`D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT/PROFILES` 枚举驱动真实 profile）、`DecodeSupport(codec,w,h,tier&,error&)`（`D3D12_FEATURE_VIDEO_DECODE_SUPPORT` 按 `(profile, 宽, 高, DXGI_FORMAT_NV12, 30/1, BitRate 0, 无加密, 帧编码非交错)` 逐块问）、GPU 字节计账（`AddBytes/ReleaseBytes/PeakBytes`，供 INFO 的 `gpu_peak_bytes`）与 `MarkLost()`（设备移除即降级）。`src/decode/decoder_d3d12.*` 的 `D3d12Backend` 以 `Kind()=IVP_LOAD_BACKEND_HARDWARE` 注册在 CPU 之后，`Available()` 反映设备与视频接口是否真在；`BackendSet` 用 `IDecodeBackend::Available()` 在排序前剔除不可用后端，`HasAcceleratedCodec(codec)` 支撑 INFO 的 `IVP_LOAD_CAP_HARDWARE_DECODE` 按“本源各层 codec 是否真有人加速”判定。
- 探测的对外形状：`ProbeD3d12(width, height)` 返回 `D3d12ProbeResult`（纯整数/字符串：设备是否可用、adapter 名称与 vendor/device id、profile 总数、HEVC Main 与 AV1 Profile 0 是否存在、该几何下两个 codec 是否可解、HEVC tier、错误文本），头文件不包含任何 `d3d12*.h`，测试可以直接 include 而不被 COM 头污染。
- 设备丢失：`GetDeviceRemovedReason()` 失败即释放设备与 profile 表，下一次调用重建；创建失败则同进程内标记失败不再重试（避免每块都付一次 `D3D12CreateDevice`）。

#### 7.2.2 D3D12 提交（N-11c）与本机的实测边界

N-11c 在 D3D12 上补齐了真实提交（`src/decode/decoder_d3d12.cpp`），HEVC 与 AV1 共用同一套结构：

- **提交形状**：`ID3D12VideoDevice::CreateVideoDecoder/CreateVideoDecoderHeap` + `ID3D12Device::CreateCommandList(..., D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, ...)`（视频命令列表只能由设备创建，`ID3D12VideoDevice` 没有 `CreateVideoDecodeCommandList`；新建的 list 已处于录制态，再 `Reset` 会 `E_FAIL`）。`D3D12_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS` 里 heap 走 `pHeap`，`FrameArguments` 交两个参数：`PICTURE_PARAMETERS`（`DXVA_PicParams_HEVC`/`DXVA_PicParams_AV1`）与 `SLICE_CONTROL`（`DXVA_Slice_HEVC_Short[]`/`DXVA_Tile_AV1[]`），压缩数据走 `CompressedBitstream`；输出纹理 `NV12`，解码前后用屏障在 `COMMON ↔ VIDEO_DECODE_WRITE` 之间切换。
- **参数集不进 bitstream**：HEVC 的参数集由 `DXVA_PicParams_HEVC` 携带（与 FFmpeg 的 d3d12va 一致），bitstream 只放 slice，每条前置 3 字节起始码，`DXVA_Slice_HEVC_Short.SliceBytesInBuffer` 计入起始码。此前 N-11b 曾把 VPS/SPS/PPS 也写进 `BITSTREAM` 解决“严格驱动 `E_INVALIDARG`”，实测**不成立**：加参数集不改变 UHD 630 的拒绝，该说法在此更正。带 `scaling_list_enabled_flag` 的流（缺 `DXVA_Qmatrix_HEVC`）直接拒绝，不做猜测性填充。
- **回读必须按 plane 走**：NV12 是 multiplanar，`GetCopyableFootprints` 要按 `PlaneCount`（`D3D12_FEATURE_FORMAT_INFO`）取**每 plane 一个 footprint**，`CopyTextureRegion` 逐 plane 一次、源 `SubresourceIndex` 用 plane 序号，再把 `layouts[0]`/`layouts[1]` 的 `Offset` 与各自的 `RowPitch` 交给 NV12→RGBA。只取一个 footprint（只覆盖 Y 平面）时，色度读到全 0，画面整幅偏绿而 Y 内容正常——这是 N-11c 调通的最后一个坑。视频命令列表本身不能 `CopyTextureRegion`，回读走独立的 `COPY` 队列 + 图形命令列表；`READBACK` 堆的资源初始状态必须是 `COPY_DEST`（`UPLOAD` 用 `GENERIC_READ`），否则 `CreateCommittedResource` 直接 `0x80070057`。
- **只承载 NV12（8-bit 4:2:0）**：输出面是 NV12，`PrepareHevc` 因此在提交前查 `DXVA_PicParams_HEVC` 的 `bit_depth_luma_minus8`/`bit_depth_chroma_minus8` 与 `chroma_format_idc`，非 8-bit 或非 4:2:0 一律 `UNSUPPORTED`，由 `BackendSet` 回落 CPU。这不是保守，是实测结论：加门之前驱动对 10-bit 4:2:0 / 8-bit 4:2:2 / 8-bit 4:4:4 都返回 `status 0`，但画面 `mean |delta|` 66~88（最差 255），`gpu warnings` 仍为 0——静默错图，比失败更糟。`hevc_test::TestNonNv12FormatsStayOnTheCpu` 用 `hevc_still_10bit.265`/`hevc_still_422.265` 在两种构建下都钉住「非 NV12 流由 CPU 服务」。要接 Main10 得先有 P010 输出面与 16 位回读，那是另一件事；在那之前不要把这层门去掉。
- **本机实测（Intel UHD Graphics 630）**：`ID3D12VideoDevice` 可用，1 个 profile（HEVC Main），`DecodeSupport(HEVC, 1920×1080)` 为可解、tier 2，AV1 Profile 0 不存在。256×144 HEVC Main 静帧（`color_range=tv`）提交返回 `status 0`、`gpu warnings 0`；修好 plane 回读后硬件输出与 libde265 的 Y 均值 117.70 对 117.91、整幅 `mean |delta|` 6.07（最差 40；这批偏差的归因在 N-11e 查清为色度矩阵用了 BT.601 整数表，修法与逐字节断言见 §7.2.5；修后在同一台机器上复跑，两条路径逐字节一致（两个几何均 `mean |delta| 0`，见 §7.2.5）），彩色条逐条正确、计时文本清晰。另有一台 Intel HD Graphics 530 的 `QueryInterface(ID3D12VideoDevice)` 返回 `E_NOINTERFACE`，探测如实报不可用。
- **能力声称**：`D3d12Backend::SupportsPixels` 由**每个 codec 一个独立开关**决定（`IMAGELOADER_D3D12_DECODE_HEVC`、`IMAGELOADER_D3D12_DECODE_AV1`，都默认 OFF，缺 `IMAGELOADER_WITH_D3D12` 时各自 `FATAL_ERROR`）。只开 `IMAGELOADER_WITH_D3D12` 不会让任何 codec 走硬件；未开开关时直调 `DecodePixels` 返回 `UNSUPPORTED` 并在诊断里写明 `compiled out`。交付构建保持两个开关 OFF：HEVC 已在 UHD 630 上做到与 libde265 逐字节一致（§7.2.5），但覆盖面只有一台机器、一种 profile、两个 256×144 级别的小几何，开闸条件与仍缺的覆盖写在 §7.2.5；AV1 本机仍没有可验证的 profile，像素级一致也还没做逐像素复核，按 §7.1 不把“能跑”当成“可声称”。
- **回读全 0 的口径**：回读扫 Y 平面发现全 0 时只调 `GpuContext::NoteWarning`（累计 `WarningCount`、保留 `LastWarning`），**仍然返回成功**、不判失败、不计回退。全 0 可能是硬件/驱动的静默行为，也可能是合法的全黑画面，判失败会把“能出图的机器”也变成回退。
- **陌生 profile 的可发现性（N-17b）**：目录之外的 profile 也要看得见、能试，否则一台“什么都解不了”的机器只能靠改代码去查。`GpuContext::ProfileReport()` 逐行打印驱动枚举到的每个 profile：GUID、命中的目录行（含 codec/位深/色度）或 `unknown (not in this build's catalog)`，再附上**用该 GUID 本身**问出的 NV12 答案（1920×1080 与 3840×2160 的 tier 或 `refused`）；报告每台设备建一次，`ProbeD3d12` 带上它，设 `IMAGELOADER_D3D12_PROFILE_REPORT=1` 时另写一行到 stderr。`IMAGELOADER_D3D12_PROFILE=<guid|name>` 可把任意一个**驱动确实枚举到的** profile 钉成选择结果（名字按目录、GUID 支持带/不带短横与大括号、大小写不敏感），用于在不改代码的前提下试陌生 profile；未枚举的 GUID 报 `forced-profile-not-enumerated`，解析不了的文本只留一行 warning 而不改变默认选择。实测这台 GTX 960M（2026-12-30）：9 个 profile 全部是目录外的 GUID，而且**每一个都答 “1080p/4K 可解、tier 2”**——说明 `DecodeSupport` 回答的是“这个 GUID 在这些几何上行不行”，不是“这 GUID 是什么 codec”，所以身份只能在目录里认定，陌生 GUID 只能作诊断，不能凭 `SUPPORTED` 就当成 HEVC/AV1 去提交（§7.2.2 静默错图的先例）。
- **陌生 profile 拿真实帧去提交的归档（2026-12-30，GTX 960M）**：可发现性只解决“看得见”，还得回答“真拿它去解会怎样”。把 `IMAGELOADER_D3D12_PROFILE` 逐个钉在这台机器枚举的 9 个目录外 GUID 上，各提交一次真实 HEVC 帧（`hevc_still.265`，128×72），**9 个全部走到同一处**：`SupportsPixels` 转为真（`backend claims HEVC: yes`），`CheckFeatureSupport(VIDEO_DECODE_SUPPORT)` 对这几何答 tier 2 放行，`DecodeFrame` 也照常录进列表，最后在 `ID3D12CommandList::Close()` 返回 `0x80070057`（`E_INVALIDARG`），`gpu decodes +0`、`warnings +0`。也就是说，驱动对“自己枚举过的 GUID”会一路答“可以”，真正的拒绝落在**录制完的列表被提交之前**，因为 `DXVA_PicParams_HEVC` 不是那个解码器要的参数布局。两条结论：(1) `DecodeSupport`/`CheckSupport` 只能证明几何，永远不能当作 codec 身份的证明，目录外的 GUID 只能做诊断，不能因为答了 `SUPPORTED` 就当成 HEVC/AV1 去提交（与本节 NV12 门那条静默错图同源）；(2) 现场排查需要看得出失败点，所以 `Close()` 失败的错误串现在带上提交用的 profile 名（`command list close failed 0x80070057 (profile forced-profile)`），否则“强钉了一个陌生 profile”和“设备真出错”在日志里长得一样。默认目录不因此改动：这 9 个 GUID 一律不登记。
- **profile 的发现与选择（N-17a）**：能解什么不再由编译期一对“codec → 一个标准 GUID”的映射决定（旧 `kProfiles[]` 要求枚举结果与 `HEVC_MAIN`/`AV1_PROFILE0` 逐字节相等，驱动给同族变体或私有 GUID 就整条路径失效）。现在拆成两半：`src/decode/profile_catalog.*` 是**硬件无关**的目录（只登记标准 profile：HEVC Main/Main10、AV1 Profile0，带 codec、位深、色度与优先级），`GpuContext::ResolveProfile` 只做“目录 ∩ 驱动枚举结果”的求交——设备代码不再知道哪个 GUID 是哪个 codec，目录也不再知道任何一台机器。选择规则按位流说话：同 codec、同色度、位深 ≥ 该流所需，取位深最接近的一行（所以 8-bit 流有 Main 就用 Main，Main10 只作兜底）。位深与色度由 `DecodePixels` 在**解析完码流之后**从 `DXVA_PicParams_HEVC` 的 `bit_depth_luma_minus8`/`chroma_format_idc` 读出再取 profile，因此 profile 是这一帧的属性而不是后端的常量（今天 NV12 门仍只放 8-bit 4:2:0，将来接 P010 只需在目录里加行，不必改选择逻辑）。拒绝带原因标签：`no-profile-on-this-driver`（驱动一个都没枚举，含只给私有不标准 GUID）与 `profile-not-supported-for-this-stream`（驱动有，但位深/色度装不下），日志因此能分清“这机器不能”和“这流不合适”。`imageloader_profile_catalog_test` 用“驱动枚举列表 + 流形状”作输入，在 CPU-only 构建里就能跑，不需要 GPU。
- **适配器选择（P1，默认适配器不一定是能解码的那块）**：`D3D12CreateDevice(nullptr, ...)` 拿的是 DXGI 的默认适配器，而默认值并不跟“谁有视频解码”有关。本机（NVIDIA GTX 960M + 已被禁用的 Intel HD 530、无显示器接在独显上）实测：默认适配器是 **Microsoft Basic Render Driver**，`QueryInterface(ID3D12VideoDevice)` 返回 `E_NOINTERFACE`，于是探测报“这台机器没有硬件解码”；显式在同一块 960M 上建 `ID3D12Device` 却拿到 `ID3D12VideoDevice` 与 9 个 profile。这类**假否定**会让整条硬件路径在一台能解的机器上被永久跳过，因此 `gpu_context.cpp` 改为显式挑适配器（`CreateDevicesOnAdapters`，N-17c 之前是只保留第一块命中的 `CreateDeviceOnBestAdapter`）：`CreateDXGIFactory1` → `IDXGIFactory6::EnumAdapterByGpuPreference(..., DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, ...)`（拿不到 `IDXGIFactory6` 就退回 `EnumAdapters1`）逐个候选，先跳过软件/WARP 适配器（`DXGI_ADAPTER_FLAG_SOFTWARE` 或 vendor `0x1414` + device `0x008c`），再试 `D3D12CreateDevice(adapter, 11_0)` 并 `QueryInterface(ID3D12VideoDevice)`；**失败只记原因并继续试下一块**，每块候选都用设备真实查询 `feature_level`（不再写死 11_0），`Adapter()` 回填主力块的名字/vendor/device/显存，全部失败时错误串列出每块被跳过的原因（`<N> enumerated: <逐块原因>`），仍是“能力答案”而非错误。`IMAGELOADER_D3D12_ADAPTER` 可按 LUID（`0xHHHHHHHH:0xLLLLLLLL`）或名字子串（大小写不敏感）钉死适配器，用于多卡机器上指定跑哪一块；没匹配上时错误串追加 `no adapter matched IMAGELOADER_D3D12_ADAPTER=<want>`。注意挑对适配器只解决“能不能拿到 video device”：同一台 960M 的 9 个 profile 里没有 `D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN`/`AV1_PROFILE0` 这两个标准 GUID，`HasProfile` 仍为假，那属于 profile 别名的事（P2）。
- **多卡按 codec 分卡（N-17c，代码已就位、真机验证等第二台多卡机器）**：一台机器上两块卡各有各的强项（比如一块只有 HEVC、一块只有 AV1），只留一块就等于把另一块的解码能力丢掉。这条也照前几次的拆法分成两半：① 规则在**硬件无关**单元 `src/decode/adapter_plan.*` 里——`Adapter{luid,name,codecs}`（`codecs` 是 `1u<<IVP_LOAD_CODEC_*` 位掩码）、`Want{codec,pin}`、`Assign(adapters, wants, fallback_pin)` 产出 `Choice{codec,adapter,verdict,reason,pinned}`：某 codec 自己的 pin 优先（`IMAGELOADER_D3D12_ADAPTER_HEVC` / `_AV1`），没有就继承通用的 `IMAGELOADER_D3D12_ADAPTER`，没有 pin 就取**第一个能服务它的卡**（reason `preferred`，即 N-17c 之前的默认行为一字不变）；pin 命中但那块卡没有这个 codec 报 `pinned-without-codec`、pin 指不到任何已枚举卡报 `pinned-not-listed`，**两种情况都不偷偷换卡**——否则“我钉了 A 卡却跑到 B 卡”会是最难查的一类问题；`Describe()` 拼成一行 `HEVC -> 0 <name> (pinned); AV1 -> 1 <name> (preferred)`。`ParseLuid` 只读整段十六进制（`0x` 可省、大小写不敏感、1~8 位），多一个冒号、9 位、尾随垃圾一律拒绝而不是半读。② 后端按结论建**每块卡一个 device**，`GpuContext` 从“一个 device + 一个 video device”变成 `devices[] + codec_device[]`（`kNoDevice = 0xFFFFFFFF`），`HasProfile`/`DecodeSupport`/`BindDevices`/`ResolveProfile`/`Disabled`/`NoteDecodeFailure` 全部按 codec 路由到 slot，`BindDevices(codec, out)` 回填 `GpuDeviceHandles{device,video,slot}`；`ProfileReport()` 变成 `d3d12-video: N device(s): <assignment>` 加每卡一段，`ProbeD3d12` 另带 `adapter_assignment`，`decode_test` 在可用设备上断言这一行非空。池与命令队列跟着加维度：`pool::Ledger::Key` 增 `device`，`DecodePicture` 首参是 `device_slot`，四类对象 miss 时把 `device` 写进对象、归还时用对象自己的 `device` 建键（**槽位绝不跨卡**，两块卡可能枚举出同一个 profile GUID）；`GetSession(slot)` 把原来那个进程级单例 `Session`（decode/copy/convert 三条队列 + 围栏 + GPU 换算状态）换成 `slot → Session` 的 map，并以 `GpuContext::Generation()` 为代次整体作废——这顺带修掉一个既有隐患：以前设备重建后旧会话仍拿着死设备的队列与围栏。**未做真机验证**（本机只有一块不声称 HEVC 的 960M，且它连标准 profile 都枚举不到，分卡端到端要么两块卡都枚举出标准 profile、要么第二台多卡机器）：`imageloader_adapter_plan_test` 把分配规则在 CPU-only 构建里钉住（默认分配、某 codec 无卡、同名双卡靠 LUID 区分、按名字 pin、pin 指不到、pin 到没有该 codec 的卡、通用 pin 仍管没有自己 pin 的 codec 但 codec 自己的 pin 优先、通用 pin 指不到时逐 codec 报 `pinned-not-listed`），`imageloader_pool_ledger_test` 增了“四类槽位都不跨卡”。单卡机器上的现场回执：960M 打 `d3d12-video: 1 device(s): HEVC -> none (no-capable-adapter); AV1 -> none (no-capable-adapter)` 与 `d3d12 assignment: ...` 同一行，`ctest` 16/16。
- **AV1 的边界**：位流解析在 `src/parser/av1_parser.*`，`DXVA_PicParams_AV1`/`DXVA_Tile_AV1` 填充在 `src/decode/av1_dxva.*`，范围只到 Profile 0 / 8-bit / 4:2:0 / NV12、偶数尺寸、tile 数 ≤ 64，10-bit/P010 本轮不做；`avif_still.avif`（Profile 1 / 4:4:4）能解析但会被明确拒绝。解析器由 `imageloader_av1_test` 逐字段钉住，**但 AV1 的 D3D12 提交还没在真硬件上跑过一帧**，`IMAGELOADER_D3D12_DECODE_AV1` 保持 OFF。
- **硬件的撤称（连续失败即整 codec 走软解）**：单块失败由 `BackendSet` 重试到 libde265/dav1d，块照常出图；但同一 codec 连续失败 3 次（`kCodecFailureLimit`）后 `GpuContext` 把该 codec 标记为 `Disabled`，`D3d12Backend::SupportsPixels` 从此返回 false——`Claims()` 随之转假，`BackendSet` 不再排它，后续块一次硬件尝试都不付，INFO 的 `IVP_LOAD_CAP_HARDWARE_DECODE` 也不再为它亮灯。任一帧成功解码即清零连败计数（`NoteDecodeSuccess`）；设备重建或 `MarkLost()` 清空全部撤称与几何缓存，让新设备拿到公平的首次尝试。撤称只写日志/`LastWarning`，不计 `hardware_fallbacks`（块已被软解服务，不是失败）。另一处省掉无谓提交：`DecodePixels` 在绑定/解析前先按 `(codec, 请求宽, 请求高)` 走 `GpuContext::DecodeSupport` 预判，拒绝即返回 `UNSUPPORTED` 并附驱动原话；该答案按 codec 记忆一份（`SupportMemo`），同几何的连续瓦片只付一次 `CheckFeatureSupport`。
- **撤称是一个硬件无关的计数器（`src/codec_claim.*`）**：连败表原来埋在 `gpu_context.cpp` 里，而那个文件只在 `IMAGELOADER_WITH_D3D12=ON` 时编译，于是这条规则唯一能验证的场合就是“手上正好有一块会失败三次的卡”，实际上从来没有。现在计数、连败上限、成功后清零、`Reset()` 全在 `CodecClaims`（`Disabled`/`Failures`/`NoteFailure`/`NoteSuccess`/`Reset`），没有 D3D 头，CPU-only 构建也编；`GpuContext` 在它自己的锁里持有一个实例，只负责把它折成那行 `LastWarning`（一次撤称只记一条 warning：`NoteFailure` 只在**触发撤称的那一次**返回真，之后该 codec 的失败不再改写日志）。`tests/codec_claim_test.cpp` 用同一份实现跑 17 条断言（两次失败仍声称、成功清零、第三次撤称、重复失败不重复警告、迟到的成功不复活、codec 互不影响、越界下标忽略、`Reset()` 后重新给三次机会），`ctest -C Release` 14/14。
- **软件兜底的口径**：HEVC 已接 libde265（`src/decode/decoder_hevc_cpu.*`，见 §7.3.1），AV1 已接 dav1d（`src/decode/decoder_dav1d.*`，见 §7.3.2），硬件不声称时分别由它们解码；AVIF/HEIF 容器已接（§13.5）。

#### 7.2.3 D3D11 路径已删除

- 按“项目只用支持 D3D12”的口径，N-11c 物理删除了 `src/decode/decoder_d3d11.{h,cpp}`，`src/gpu_context.*` 重写为 D3D12 版，`backend_select.cpp` 不再有 `IMAGELOADER_HAS_D3D11` 分支，CMake 去掉 `IMAGELOADER_WITH_D3D11` 与 `d3d11` 链接（git 历史仍可回溯旧实现）。
- 依赖面同步：`src/parser/hevc_parser.*` 与 `src/decode/av1_dxva.*` 去掉 `<d3d11.h>`（DXVA 结构与 `windows.h` 即可），`src/source.cpp` 与 `tests/decode_test.cpp` 的宏改到 `IMAGELOADER_HAS_D3D12`。
- 影响：只有 D3D12 一条硬件路径，`build`（CPU-only）与 `build-d3d12` 两套构建是唯一验收组合；D3D11 时代“同机 D3D11 可用但 D3D12 不可用”的机器（如 HD 530）现在直接走 CPU，不再有第二条硬件路径可试。

#### 7.2.4 统计与可观测口径（N-11d）

硬件路径的每个数字都必须指向真实发生过的事，N-11d 把四个计数器与 INFO 的口径一起钉住：

- **`gpu_peak_bytes`（契约字段）**：只由 `GpuContext::AddBytes/ReleaseBytes` 记账，收支都走同一条路径——输出 `NV12` 纹理、回读堆、解码 scratch 在 `DecodePicture` 里成组加上，成功或任一步失败都在退出前成组减掉，所以峰值等于“单次提交的瞬时占用”，稳态 `Bytes()` 恒为 0。当前没有后端长期占用 GPU 预算（P1-4 的纹理缓存才需要），所以这个字段在只有 CPU 后端时的 0 是真实值，不是没接线。
- **常驻对象池（P1-4b，`ResidentPool`，`decoder_d3d12.cpp` 内）**：解码的固定开销大多不在像素换算，而在对象创建，所以池化五类对象——`ID3D12VideoDecoder`+`ID3D12VideoDecoderHeap` 对（键 device 槽位 + profile GUID + w + h）、NV12 输出 surface（键 device 槽位 + w+h）、readback 缓冲、bitstream upload 缓冲，以及**视频解码的 allocator + list 对**（键只剩 device 槽位，见下）。`Acquire*/Release*` 配 RAII lease，任何提前返回都把对象还池；中途失败（surface 已进入 `VIDEO_DECODE_WRITE` 却没拷出来、list 已录制一半）直接丢弃，不入池。池是进程级（一个 `GpuContext`）、以 `GpuContext::Generation()` 为代次（设备创建或丢失都会 +1，下次取用时整体清空，绝不交出死设备的对象）、按常驻字节预算收敛：**两个独立预算**（device 64 MiB / staging 64 MiB，见下一条），`IMAGELOADER_D3D12_POOL_MB` 覆盖 device 本、device 设 0 即整体关池（A/B 与回归用），`IMAGELOADER_D3D12_STAGING_MB` 覆盖 staging 本。**池的记账与策略已从后端拆出**（`src/decode/pool_ledger.*`，`pool::Ledger`）：哪些对象闲置、请求能复用哪一个（先按 `device` 分卡——N-17c 之后两块卡不会拿到同一块卡的对象——再 decoder 按 profile+几何、surface 按几何、buffer 按堆 +“不小于请求且不超过 2 倍请求”、command 对按归还顺序）、预算该淘汰谁、代次变化该整体清空，全在没有 D3D 头的单元里；`decoder_d3d12.cpp` 只剩“对象放在按 id 索引的 map 里”和“把账本的结论翻成 COM 与 `GpuContext` 调用”。这样这套规则在无设备的机器上也能断言（`imageloader_pool_ledger_test`），此前只能在能解码的机器上随 `d3d12 pool:` 行人工核对。
- **两本账**：`AddBytes/ReleaseBytes` 记「单次提交在飞」（稳态 `Bytes()` 恒 0，上面那条断言不变）；`AddResidentBytes/ReleaseResidentBytes` 记池里常驻。对象被借出时常驻账立减、由在飞账接管，所以预算管的是「闲置占用」，不限制单次解码的工作集。`PeakTotalBytes()` 是两者之和的峰值；`INFO.gpu_peak_bytes` 目前仍报在飞峰值（契约字段不动，改合计留到 §16 的 v0.2 收口）。
- **预算只比闲置对象，不比全局常驻**（4K 压测后修正）：`Trim()` 原来拿全局 `ResidentBytes()` 跟预算比，而全局还含池管不动的资源（GPU 换算的 33 MB 目标缓冲），于是 4K 工作集（readback 33 MB + surface 12.4 + decoder heap 13.4 + command 1 ≈ 60 MB）加上目标缓冲看着就超了 64 MiB，**每块都把 surface / decoder / readback 淘汰、下一块再重建**——`pool+record` 因此一直停在 2.9~3.9 ms 而不是 0。改成只累加池自己容器的字节（`IdleBytes()`）后，同一预算下 `pool+record` 变成 **0.04 ms**，4K 20 次均值 30.9 → 29.3 ms。工作集经验值约 **7.2 字节/像素 + 1 MiB**（4K ≈ 60 MB，恰好卡在默认 64 MiB 内）；更大的瓦片（8K ≈ 240 MB）要么提高 `IMAGELOADER_D3D12_POOL_MB`，要么接受重建。
- **双预算：常驻对象拆成 device / staging 两个预算（P1-4b 收口）**：上面那条 4K 工作集 60/64 的紧贴感，有一半是被 **readback 33 MB 挤出来的**——它和 surface 是完全不同用途的对象，却共用一个上限，而且 `Trim()` 的淘汰顺序把 buffer 排在 surface 之前（等于「搬运缓冲先死、解码对象后死」）。现在按用途分本：`Kind::Buffer`（READBACK/UPLOAD）进 **staging 本**，decoder 对 / surface / command 对进 **device 本**，各自独立上限、各自淘汰（staging 按归还顺序淘汰 buffer；device 按 decoder→surface→command 淘汰），互不侵占。默认各 64 MiB，`IMAGELOADER_D3D12_POOL_MB` / `IMAGELOADER_D3D12_STAGING_MB` 分别覆盖；device 本设 0 仍是「整池关」，staging 本设 0 是「一块缓冲都不留」。副作用是 4K 的 device 工作集从 60 MB 降到 **27 MB**（12.4 + 13.4 + 1），从此预算内很宽裕。**staging 复用加了浪费上限**（`kStagingWasteFactor = 2`）：一个闲置缓冲只有在 `[请求, 2×请求]` 内才被复用，否则宁可新建——否则 1080p 的请求会占住 33 MB 的 4K 回读，下一块 4K 又得重建它（`Ledger::Matches` 里用除法比较，避免大数值溢出）。两本预算都经 `GpuContext::NotePoolBudget` 上报，后端构造时就锁存（`CreateD3d12Backend` 里先 `ResidentPool::Instance()`），所以**没有解码能力的机器也会打出** `d3d12 pool budgets: device … staging …`（本机 960M 2026-12-31 实测 `67108864 / 67108864`）；有解码时那行 `d3d12 pool: hits … misses … resident …` 也带上两本预算。账目规则由 `imageloader_pool_ledger_test` 钉住（两本互不侵占、device 本按 decoder→surface→command、staging 本按归还顺序、2× 浪费上限的边界、staging 本为 0 时不保留缓冲而 device 本仍池化）。**未做**：GPU 纹理 LRU——方案 B（硬件瓦片不入缓存、允许重复解码）已经把「纹理缓存在哪一层」这个问题绕开，硬件瓦片解码完只借用回读，不在显存里留副本；真要缓存纹理得先在 `READ_TILE`/`READ_VIEW` 之间定一个跨请求的纹理键（目前没有），所以这一项按方案 B 不落地，P1-4 剩下的是真机量 staging 池的收益（≥4K 口径）。
- **实测（UHD 630，128×72 静帧 + 逐段计时，池生效后、换算仍是双精度时）**：冷启动的 `decoder-pair` 4.6~6.7 ms、`buffers` 0.3~2.3 ms、`surface` 0.4 ms 从第二次解码起降为 0；每块仍要付的是 `record`（allocator/list 创建 + 录制）4~7 ms、`decode+wait` 1.1~1.3 ms、`copy+wait` 3~3.9 ms、`convert`（NV12→RGBA 双精度）8~11 ms。整块：1024×576 池开 23.9 ms / 池关 26.6 ms（libde265 17.7 ms）；1920×1080 58~59 ms（libde265 53~59 ms）；3840×2160 191.6 ms（libde265 224.7 ms）。结论：池压掉了「每个新瓦片都要付一次」的创建成本，但瓦片级（≤1080p）仍与 CPU 持平或略慢，硬件只在大幅面赢；下一个收益点是 `convert`，allocator/list 是否也池化排在其后。
- **像素换算改成 Q32 定点（P1-4b 后续，`nv12_convert.cpp`）**：`convert` 曾是单块最大的一笔（上面 8~11 ms），原因不是算法而是形式——`LimitedUnit` 每像素两次 double 除法，`ToSixteen` 每像素三次 `std::lround`（CRT 调用）。改成「把三个步骤从数学上等价改写，而不是换成近似」：

  \[
  \mathrm{ToByte}(\mathrm{ToSixteen}(v)) = \left\lfloor \frac{\mathrm{lround}(v \cdot 65535)}{256} \right\rfloor = \left\lfloor v \cdot \frac{65535}{256} + \frac{1}{512} \right\rfloor
  \]

  于是每个通道只需一次乘法加一次移位（`(v_q * 65535 + 2^31) >> 40`，`v_q` 是 Q32 定点），表按样本预生成，四舍五入仍然只发生在「和」上、与软件路径同一步。等价的判据是差分而不是推导：对全部 256³ 个 (Y, Cb, Cr) 三元组（50 331 648 个通道样本）比较定点式与软件路径的 double 式，**零差异、最大偏差 0**；同时也验证过「整数有理式（公共分母 219·224·10000 + 常量除法）」同样零差异，但它比双精度表还慢（3 次 64 位常量除法），所以没有采用。
- **4K 单块的预算（逐段计时，池热后的稳态）**：`record`（allocator/list 创建 + 录制）4.1~4.6 ms、`decode+wait`（4K HEVC 真解码）9.5~9.9 ms、`copy+wait` **27.5~29.5 ms**、`convert` 25.2~27.1 ms，`support / surface / decoder / buffers / map / crop` 全部 ≈0（被池和表吃掉），合计 67.9~70.0 ms。**`copy+wait` 是当前最大的一笔**，且它是拷贝引擎本身的时间而不是等待延迟：把 `SetEventOnCompletion` + `WaitForSingleObject` 换成对 `GetCompletedValue` 的轮询，这段仍是 27.5~27.8 ms（12.4 MB / 27.5 ms ≈ 450 MB/s，`READBACK` 堆是写合并内存，这类回读带宽本来就低）。所以下一步的杠杆不是“更快的 memcpy”，而是**让拷贝与下一块的解码重叠**（decode 队列与 copy 队列本就是两个队列，现在被“解一块等一块、拷一块等一块”串成了直线）；`convert` 则是纯计算，向量化即可。
- **读回的成本按 texel 算，不按字节算**（同机 `copyprobe`，4K，5 次均值）：线性 buffer 拷贝 11.9 MB / 4.25 ms = **2792 MB/s**；NV12 texture 12.7 MB / 28.7 ms = **441 MB/s**；R8 texture 7.9 MB / 17.1 ms = **463 MB/s**；RGBA8 texture 31.6 MB / 13.8 ms = **2287 MB/s**。也就是说 texture→buffer 这条 2D 路径按 texel 计价（约 2 ns/texel），与字节数几乎无关：同一帧的 RGBA（31.6 MB）比 NV12（12.7 MB）快一倍多。这条数据决定了下一步的方向——把 NV12→RGBA 搬到 GPU 上做完再回读 RGBA（≈14 ms），比“回读 NV12（≈28 ms）+ CPU 换算（≈25 ms）”少一半以上，而且回读量不再是瓶颈。
- **并发提交会让设备消失，重叠只能在一个提交内部做**：把全局锁换成“每路一个 session”（各自队列）后，4 线程 4K 掉到 0.6 tiles/s、16 次里 10 次失败，`peak bytes` 涨到 103 MB；改成共用一条 decode 队列 + 原子 fence 值（copy(N) 与 decode(N+1) 本应并行）同样在几块内 `device removed 0x887a0006`（`D3D12CreateDevice failed 0x887a0006`）。对照：退回到全局串行后，4 线程仅 1.26×（92 → 73 ms/tile），本身就是“线程被一条锁串起来”的证据，但驱动承受不了第二种做法。结论：`mutex` + 一次一块是驱动约束，不是实现偷懒；想隐藏那 27 ms 回读，只能让**同一个提交**少做一次慢回读（GPU 侧换算 + RGBA 回读），不能靠跨提交流水。
- **NV12→RGBA 的 32 位定点向量化走不通**：Q14（三项和 ×65535，`mullo_epi32` + 移位）对全部 256³ 三元组差 268 578 个通道样点（±1）；Q30（2^-31/项，64 位乘积）差 2 个。根因是 double 路径本身贴着舍入边界（`x = 17919.49999` / `47615.50001`，距整数 4e-8），Q32 表恰好落在正确一侧，任何更粗的表都会翻边。所以向量化必须保住 Q32 的逐项精度（64 位乘积 + 逐 lane 比较），或者改用 GPU 侧同一套 Q32 整数式；不能用“看起来等价”的 Q14/Q30 近似。
- **一次 D3D12 提交的对象创建开销已经被池吃干净**：冷启动首块 `surface` 2.0~2.3 ms、`decoder-pair` 3.9~4.6 ms、`buffers` 1.7 ms，第二块起全部归 0；`record` 每块仍要付 4 ms 左右（allocator + list 是每次新建的，还没池化）。
- **allocator + list 也池化（同一节后续）**：4K 逐段计时把 `record` 拆开后才看清——`pool+record` 这一段是 8.6~9.8 ms，比 4K 的 HEVC 解码本身（3.8~4.1 ms）还贵，因为 `CreateCommandAllocator` + `CreateCommandList(VIDEO_DECODE)` 每块新建一次。改成 `PooledCommandPair`（allocator + `ID3D12VideoDecodeCommandList`，无键、命中后 `allocator->Reset()` + `list->Reset(allocator)` 即可复用）后这一段降到 **2.7 ms**；`list` 在创建时先 `Close()`（否则首次 `Reset` 是 `E_FAIL`，见 §7.2.6），只在 fence 通过后还池。4K 整块（20 次均值、池开、GPU 换算）**47.60 → 30.9~31.1 ms**。
- **逐段口径（改成每家一段后重测，同一流、默认预算）**：`pool+record 0.04 / decode+wait 3.7 / convert-setup 0.01 / convert-record 0.07 / convert-wait 13.9 / map 0.01 / assign 9.0 / crop 0.02`，`backend-total 26.9 ms`（含 TRACE 自身开销），关掉 TRACE 的 20 次均值 29.3 / 32.6 ms（机器负载不同两次）。两件事要记清：①`pool+record` 从 2.9~3.9 落到 0.04 是上面「预算只比闲置对象」的修正，不是 command pair 的功劳；②`convert-wait` 13.9 ms 里没有 CPU 工作，它就是「Dispatch + 33 MB `CopyBufferRegion` 到 readback」的 GPU 等待，与 **2.8 GB/s** 的 PCIe 回读带宽对得上（1080p 8.3 MB 只要 3.3 ms，同费率），所以这一段是带宽地板，不是可优化的计算。
- **`IMAGELOADER_D3D12_TRACE=1`**：上面的逐段数字出自 `decoder_d3d12.cpp` 内一个环境变量控制的 `StageTrace`（`support-query / pool+record / decode+wait / convert-setup / convert-record / convert-wait / map / assign / crop / backend-total`），每行是**该段自己的耗时**（`Lap()` 打到上一行，而不是从函数入口累计；早期版本打的是累计值，读的时候要自己相减），默认关闭、关闭时只多几次 `steady_clock::now()`。写作时要注意两件事：①它报的是**单块**，`hevcbench` 报的是含首块冷启动（PSO 编译、目标缓冲创建、首次触页）的均值，两者差 8~15 ms；②4K 下 TRACE 自身会让均值胖 6~8 ms（stderr 无缓冲，每块十几次写到重定向文件），所以均值必须在关掉 TRACE 时取，逐段比例才用 TRACE 取。
- **换算改后重测（同机同流，池开）**：换算本身 1024×576 11.9 → 2.2 ms、1920×1080 40.6 → 7.3 ms、3840×2160 159.7 → 27.4 ms（对旧实现 5.4~5.8×）。整块：1024×576 20.3 ms（libde265 17.0）、1920×1080 36~43 ms（libde265 54~56，硬件反超）、3840×2160 85~98 ms（libde265 207~222，2.3×；区间来自首块冷启动与 6 次重复的均值）。128×72 小图仍输给 libde265（固定开销约 13 ms 打底），这是尺寸决定的，不是换算的问题。
- **性能目标的边界（用户口径，2026-12-29）**：只对大图（≥4K 幅面）做性能评估与优化，小于 4K 的图像只保正确性、不追耗时。因此小图那 13 ms 固定开销不再当待办；衡量任何一项优化的收益，一律看 3840×2160 及以上的整块耗时（当前 85~98 ms，其中换算 25~27 ms、回读 27.5 ms）。
- **`Decodes()`（仅内部可观测）**：`D3d12Backend` 只在整幅画面走完提交、回读、NV12→RGBA、显示裁剪之后调一次 `NoteDecode()`；失败、被开关拒绝、裁剪越界都不计数。契约没有“解码次数”字段，这个计数器是 `decode_test` 与探测器证明“后端真干过活”的唯一依据，也是把 `SupportsPixels` 的声称与实际动作对齐的证据。
- **`WarningCount()/LastWarning()`**：只记“驱动收下提交却交回全 0 表面”这一类**不算失败**的事件（§7.2.2），不改状态、不计 `hardware_fallbacks`、不让 `backend_active` 变。
- **`backend_active`/`hardware_fallbacks`/`IVP_LOAD_CAP_HARDWARE_DECODE`**：三者分别取 `BackendSet::LastBackend()`、`BackendSet::Fallbacks()`、`HasHardwareBackend()`；未声称的块、宿主首选了未注册后端，都不进 `hardware_fallbacks`（不是硬件失败）。
- **验收断言**（`tests/decode_test.cpp`）：D3D12 构造块打印 `d3d12 stats: decodes/warnings/peak/live` 并在开关关闭时断言解码计数不动、警告不增、`Bytes()==0`；HEVC 源块在 `IMAGELOADER_HAS_D3D12` 下断言一次解码后 GPU 记账归零（不泄露每块预留）。
- **仍未收口**：硬件输出与 libde265 的 `mean |delta|≈6`、最差 40 的归因已在 N-11e 查清并修掉（色度换算用的是 BT.601 整数表，见 §7.2.5），修后在 UHD 630 上复跑两个几何均为 `mean |delta| 0`；剩下的不是对齐问题，而是覆盖面（大分辨率、10/12 bit、4:2:2/4:4:4、多 slice），见 §7.2.5。

#### 7.2.5 NV12→RGBA 与软件路径对齐（N-11e）

- **问题**：N-11c 的硬件输出与 libde265 有 `mean |delta| 6.07`、最差 40，当时归因于“色度上采样近似”。逐条复核后归因错了：`nv12_convert.cpp` 用的是**整数 BT.601 表**（`(Y-16)*298`、`R += 409*(Cr-128)`、`B += 516*(Cb-128)`），而软件路径 `decoder_hevc_cpu.cpp` 用的是 BT.709（`1.5748/-0.1873/-0.4681/1.8556`）。Y 系数两条路几乎相同（298/256=1.1641 对 255/219=1.1644），所以亮度看着对；饱和色在两条矩阵下的红蓝分量差可达 20~40 级，正好对应最差 40。
- **修法**：`ConvertNv12ToRgba` 改成**逐字复用**软件路径的三步——`LimitedUnit`（(sample-16)/219 或 /224 并夹到 0..1）→ `ToSixteen`（`lround(unit*65535)`）→ 取高字节（`>>8`，即 `pixel_format.cpp` 的 `ToU8`），色度仍取最近邻 `(x>>1, y>>1)`（软件路径的 `x >> sub_x`），不引入双线性：两条路要能逐像素比对，就不能一条最近邻一条插值。
- **可验证的部分（本机即可）**：`decode_test` 在 `IMAGELOADER_HAS_D3D12` 下跑两个用例——(1) 手工构造 4×4 NV12（limited 黑、limited 白、饱和红），断言黑=0/白=255/红落在 198~204（BT.601 表会给 ~179，等于把矩阵钉死）、红像素 G/B 为 0；(2) 用共享夹具 `tests/data/hevc_still_yuv420.raw` 打包成 NV12 后与测试自己按软件路径公式重算的结果逐通道比对，实测 **worst = 0**，即转换层与软件路径逐字节一致。
- **代价与后续（P1-4b 后续，已完成）**：逐像素双精度运算（1080p 约 2M 像素）曾是本节留下的账，实测 8~11 ms 一块 1024×576。后续按「等价定点」落地：`floor(lround(v·65535)/256) = floor(v·65535/256 + 1/512)`，`v` 用 Q32 定点，每通道一次乘法加一次移位，系数与舍入与本节一致——差分判据是对全部 256³ 个 (Y, Cb, Cr) 三元组（50 331 648 个通道样本）与本节的双精度式比对，**零差异**。换算降到 11.9 → 2.2 ms（1024×576），`worst = 0` 这条断言仍在，另外 `tests/nv12_test.cpp` 把软件路径的三步逐字复制进测试、逐像素比对库输出，成为仓库内的常驻门禁（CPU-only 与 D3D12 两种构建都跑）。详见 §7.2.4。
- **真机复核（2026-12-29，Intel UHD Graphics 630）**：把 `IMAGELOADER_D3D12_DECODE_HEVC=ON` 的验证构建（`build-d3d12`，Ninja）直接调 `CreateD3d12Backend()` 与 `CreateHevcCpuBackend()` 解同一流、逐字节比：256×144（`iv_hevc_main_test.265`）两侧 Y 均值同为 117.91、**`mean |delta| 0.0000` / 最差 0**，`gpu warnings 0`、`status 0`；128×72（`tests/data/hevc_still.265`）两侧 Y 均值同为 95.03、同样 **0 / 0**。HEVC 解码是规范精确的变换，两条路径逐字节相同才是应有结果——这同时反证了 6.07 的来源就是换算表，而不是“上采样近似”。该验证构建下 `ctest` 8/8（`hevc_test` 的两条门禁断言已按开关分支，见 §7.2.2）。
- **覆盖面（2026-12-29，同机同构建，ffmpeg/libx265 生成的单帧）**：8-bit 4:2:0 的 1024×576、1920×1080、3840×2160 与 1920×1080 多 slice（`slices=4`）四条均 **`mean |delta| 0` / 最差 0**；10-bit 4:2:0、8-bit 4:2:2、8-bit 4:4:4 三条在加门**之前**硬件也返回 `status 0`，但画面是错的（`mean |delta|` 83.1 / 88.0 / 66.6，最差 255，`gpu warnings` 仍为 0，即静默错图）。根因是输出面只有 NV12：驱动不拒绝这些流，直接把它们解进 NV12 交回来。修法是在 `PrepareHevc` 里按 `DXVA_PicParams_HEVC` 的 `bit_depth_*_minus8` 与 `chroma_format_idc` 拒绝（见 §7.2.2），加门后三条均为 `status 2` 并回落 libde265；12-bit 4:2:0（`-pix_fmt yuv420p12le`，profile main12）是加门之后才生成的，没有加门前的错图对照，但同一根因、同一道门：`status 2`、libde265 `status 0`。`hevc_test` 新增的 `TestNonNv12FormatsStayOnTheCpu` 用 `hevc_still_10bit.265`/`hevc_still_12bit.265`/`hevc_still_422.265` 三条夹具在两种构建下都断言「非 NV12 流由 CPU 服务」，几何与位深从各自 SPS 读（`FindHevcSps`），不再写死常量。
- **开关仍默认 OFF 的理由**：8-bit 4:2:0 已覆盖到 4K 与多 slice，但 10/12-bit、4:2:2/4:4:4 目前**恒走 CPU**（有意为之，不是缺覆盖），更关键的是只验过一台 UHD 630、一种 profile（HEVC Main），向其他驱动/机型铺开前不把“这台机器对”当成“处处对”。
- **仍未实测的一条路**：`scaling_list_enabled_flag` 的拒绝路径始终没有流可跑——x265 没有该选项（`ffmpeg -h encoder=libx265` 无 `scaling`，`test` 也无 `scaling_list` 参数），kvazaar / HM 参考编码器未接入。按「未实测的拒绝路径」记录，不再当待办追；带来的风险有限（该类流会落到 `UNSUPPORTED` 走 CPU，不会出图）。
- **待做**：其他驱动与机型的抽样（NVDEC / AMD / Intel Arc 至少各一台），之后讨论交付构建是否开闸；开闸只需把 `IMAGELOADER_D3D12_DECODE_HEVC` 默认改 ON 并同步 §16 的 v0.2 验收。

#### 7.2.6 NV12→RGBA 搬到 GPU（计算着色器，与 CPU Q32 逐字节相等）

- **为什么**：§7.2.4 的两条数据把方向钉死了——回读按 texel 计价（NV12 texture 441 MB/s、RGBA8 texture 2287 MB/s，同一帧 RGBA 比 NV12 快一倍多），而 CPU 换算一块 4K 要 25~27 ms。把换算放在 GPU 上、回读直接是 RGBA，等于同时砍掉「最慢的一段计算」和「最慢的一次回读」：4K 稳态从 `copy 27.5 + convert 25~27` 换成 `convert + readback ≈ 16`。
- **着色器的四条硬约束**（都是实测踩出来的，别按直觉改）：
  1. NV12 资源上的 SRV 必须**按平面**建：`Format` = `R8_UNORM`（luma）/`R8G8_UNORM`（chroma）、`Texture2D.PlaneSlice` = 0/1、`Texture2D.MipLevels` **必须显式写 1**。写 `DXGI_FORMAT_NV12` 或把 `MipLevels` 留 0 会拿到 `0x887a0001` 并把设备移除；`VIDEO_DECODE_REFERENCE_ONLY` 的资源连普通 flag 创建都不行（`E_INVALIDARG`）。
  2. 计算着色器需要**自己的队列**：COPY 队列不能 `Dispatch`，视频解码列表也不能，所以 `Session` 多一条 `COMPUTE` 队列 + 围栏。
  3. 着色器里**不能用 `round()` 做 Q32 取整，也不要依赖 double**：FXC 在 `cs_5_1` 下把 double 的 `round()` 编成 `dtof → round_ne → ftod`（先降到 float32 再回来），这套写法算不对（探针实测输出全 0 / 通道错位）。
  4. `CreateCommandList` 返回的 list 处于录制态，**空列表必须先 `Close()`**，否则第一次 `Reset()` 分配器就是 `E_FAIL`（第一版就是这样让每一块都失败）。
- **整数式与 CPU 同源**：Q32 表按 `(low, high)` 两个 `uint32` 上传成 `ByteAddressBuffer`、用 `Load2` 取；求和用 32 位加法 + 进位模拟 64 位有符号加/取负；`ByteFromQ32` 用 32 位分步复刻 `(v*65535 + 2^31) >> 40`（`high16 = lo>>16`、`low = (lo&0xffff)<<16`、`productLo = low - lo`、`productHi = high16 - borrow`、加 `0x80000000` 取进位后 `>> 8`）。表来自 `nv12_convert.cpp` 新导出的 `CopyNv12Q32Tables()`，所以「改 CPU 换算就是改 GPU 换算」。
- **等价判据是差分，不是推导**：全部 256³ 三元组（50 331 648 个通道样本）着色器式与 Q32 参考**完全一致**；1024×512 探针 `0 differing bytes of 2097152, worst 0`；端到端 4K 用 `s_3840x2160_8b_420.265`，硬件瓦片在 `IMAGELOADER_D3D12_GPU_CONVERT=1` 与 `=0` 两次运行里 FNV-1a 相同（`bd355551e739db71`，33 177 600 字节），即整幅逐字节一致。
- **实测（UHD 630，同流，池开，20 次）**：4K 整块 **21.5 / 22.3 ms**（前者是回收缓冲、`DecodedTile` 由调用方复用；后者是 transient 借用回读 + 宿主行拷，即 `READ_TILE` 的真实路径）对 **51.1~53.8 ms**（GPU 换算关、CPU 换算），约 2.4×；对 Q32 落地前的 81.7 ms 是 3.8×。逐段（TRACE 单块）：`decode+wait 3.7 / convert-wait 13.9 / assign 9.0（借用路径为 0）/ pool+record 0.04`。池关 + GPU 开 43.45 ms（多出来的是每块重建 allocator/list 的 8~9 ms，见 §7.2.4）。换算+回读的独立探针 16.03 ms（1974 MB/s of RGBA）——§7.2.4 的 texel 计价在这里兑现：同帧 RGBA 的回读比 NV12 快一倍多，`copy+wait` 那 27.5 ms 随之消失。
- **剩下的两笔都是「搬字节」，不是可优化算法**：`convert-wait` 13.9 ms 是 33 MB DEFAULT→READBACK 的拷贝（2.8 GB/s，1080p 同费率 2.5 GB/s），`assign` 9 ms 是把这 33 MB 从写合并内存读进 `out.pixels`（探针里暖目标纯 memcpy 3.95 ms，其余是每次新建 33 MB `vector` 的首次触页）。在不改契约的前提下，前者已被 GPU 换算压到底（换算本身藏在同一段等拷贝的时间里），后者只能靠宿主直读 arena 才消得掉。
- **两次数字不要混用**：`47.60 → 30.9` 是「allocator/list 池化」，`30.9 → 29.3` 是「池预算只比闲置对象」（§7.2.4），`29.3 → 21.5` 是「瓦片缓冲回收 + 借用回读」（本节末尾两条）；`81.7 → 47.6` 才是 GPU 换算本身。这些收益都只在大图上成立，小图仍是固定开销打底（用户口径：<4K 只保正确性，§7.2.4）。
- **常驻与回落**：RGBA 目标缓冲（4K 33 MB）按需增长、比上次大就重建，走常驻账（`AddResidentBytes`），`ResetSession`（设备丢失/重建）时 `ReleaseResidentBytes` 归还；表与 dims 只有 10 KiB，随 session 释放。任何一步失败都 `NoteWarning` 并让**这一块**回落到 CPU 回读；着色器编译或根签名失败是「一次判定、永久 CPU」（`tried = true`），设备丢失则 `MarkLost` 丢块。全 0 表面的判据换成 RGBA 版（`IsZeroSurfaceRgba`，alpha 恒 `0xFF`，所以只有完全没跑过的缓冲才会命中）。
- **计算着色器的 profile 按设备能力挑，失败换一个**：`cs_5_1` 名义上要 feature level 11_1、`cs_5_0` 只要 11_0，而这段着色器只用 32 位整数（约束 3 已经把它钉死在整数式），5.1 的独占能力一个都没用。`EnsureGpuConvert` 因此先 `CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)` 问出设备的最高级别：≥11_1 先试 `cs_5_1`，否则先试 `cs_5_0`，编不过再换另一个，两个都编不过才一次性永久走 CPU。编成的那个记在 `GpuConvertState::shader_profile`，`IMAGELOADER_D3D12_TRACE=1` 时打一行 `gpu convert shader: cs_5_0`——以后现场看到「GPU 换算没生效」，先看这一行和 `convert_error` 里带的两个 profile 诊断。
- **实测（GTX 960M，FL 11_0，2026-12-30，独立探针跑仓库自己的着色器文本 + `CopyNv12Q32Tables`）**：`cs_5_1` 与 `cs_5_0` **都能编译、都能建 PSO、都能 Dispatch**，1080p 与 4K 的读回都与 CPU Q32 路径逐字节相同（4K `worst channel delta 0`，33 177 600 字节 0 差异）。即 11_0 上 `cs_5_1` 并非必然被拒（NVIDIA 驱动接受，因为这个着色器没碰任何 5.1 独占指令），回落是留给真正拒 5_1 的驱动/部件的路，不是这台机器缺的那一块；像素上两条路径等价，所以「按能力挑」不带来任何差异。
- **`IMAGELOADER_D3D12_GPU_PROFILE`：让“换一个 profile”真的能被跑到**。这台 960M 两种 profile 都吃，所以“回落”在本机永远不会自己发生——但“先试另一个”的路径仍需要一次真解码来证明它不只是纸面分支。该变量取 `cs_5_0` / `cs_5_1`，只钉“先试哪一个”，失败照旧换另一个；写成别的值时保留设备自己的判断并在 stderr 说一次（拼错不会被静默忽略）。配合上面那条实测（两条 profile 逐字节等价），把 `IMAGELOADER_D3D12_GPU_PROFILE=cs_5_0` 跑一遍 4K 就是这条路径的现场证据，`IMAGELOADER_D3D12_TRACE=1` 打出的 `gpu convert shader: cs_5_0` 是它的回执。
- **开关**：`IMAGELOADER_D3D12_GPU_CONVERT`（`=0` 走 CPU 换算，默认开），与 `IMAGELOADER_D3D12_POOL_MB` 一样是给 A/B 与回归留的口子。构建上 `d3dcompiler` 随 `IMAGELOADER_WITH_D3D12` 一起链入（运行期编译内嵌的着色器源码，不多带二进制；`d3dcompiler_47.dll` 自 Win10 起随系统）。
- **瓦片缓冲回收（省掉缺页）**：`assign` 那 7~9 ms 里只有约 4 ms 是 memcpy，其余是每次新建 33 MB `vector` 的首次缺页。新增 `TileBufferPool`（`src/tile_buffer_pool.h`，进程级单例、2 个槽位、单块上限 64 MiB、常住上限 `kMaxTotalBytes` = 2 × 64 MiB、满了或超限就丢），`Source::GetTile` 造瓦片时取暖缓冲（`MakeTile()` 带自定义 deleter，瓦片销毁时把容量还池），`format_hevc`/`BackendSet::DecodePixels` 改成把缓冲一路带进后端而不是各建一个局部再 move 覆盖。这块内存是宿主预算看不到的 scratch，所以上限可以用 `IMAGELOADER_TILE_POOL_MB` 往下调（`0` 关掉回收，高于默认值一律夹回默认），`imageloader_decode_test` 收尾打一行 `host tile pool: limit/resident/slots/taken/given/dropped` 供现场核对；账目本身由 `imageloader_tile_buffer_pool_test` 钉住（槽位满即丢、单块上限 64 MiB 即丢、超出常住上限即丢、空缓冲不占槽不计账、`Clear()` 只放内存不改 taken/given、`0` 与夹回默认这两个环境分支——环境值按进程锁存，所以后两个分支用重新执行自己的方式验证）。`ResidentPool` 是另一半，账目现在由 `pool::Ledger` 管（§7.2.6 常驻对象池那条），`imageloader_pool_ledger_test` 在无设备时钉住复用匹配、淘汰顺序、预算与代次清空；真设备上仍可随 `imageloader_decode_test` 的 `d3d12 pool: hits +N, misses +N, resident N B` 行核对它确实按这些规则发了对象。4K 20 次均值 **27.5 → 21.5 ms**（同一流、同一台 UHD 630，块字节 FNV-1a 不变）。
- **借用回读（4K `READ_TILE` 只拷一次）**：`DecodedTile` 增 `transient`/`borrowed`/`keep_alive` 与 `Data()`/`Bytes()`/`Owned()`/`Materialize()`。`READ_TILE` 未命中走新的 `Source::GetTileTransient`：D3D12 在 `converted_on_gpu` 且无需 conformance crop 时**不拷**，直接把映射区交给瓦片，readback 的 lease 进 `ReadbackFrame` 跟着瓦片活（销毁时先 `Unmap` 再还池），其余对象照常立刻还池；命中仍走缓存（`GetTileTransient` 不传 `no_cache`，只把 `transient` 置真：查找照旧能命中缓存，未命中的瓦片一律不放行入缓存，包括 crop 后退回的 owned 瓦片）。规则有三条且是硬性的：借用瓦片**不入缓存**（`GetTileImpl` 只放行 owned 瓦片）、**不被采样**（`view_renderer` / `pixel_format` 都换成 `Data()` 读取，且它们只会拿到 materialize 过的瓦片）、**只被读一次**（WC 内存 2.8 GB/s）。非 transient 调用（`READ_VIEW`/`Prefetch`）在 `GetTile` 里 `Materialize()` 一次，语义与今天一致。4K `decode + 宿主行拷` **22.3 ms**（对老的 `assign` + 另行行拷 ≈ 32 ms），字节与 owned 路径逐字节相同（`bd355551e739db71`）。目标几何与编码几何不一致（需要 crop）或走 CPU 换算时自动退回 owned 路径。**这条规则本身现在也搬出了 D3D 文件**：`CanBorrowReadback(transient, coded_w, coded_h, display_w, display_h)` 是 `nv12_convert.h` 里的纯谓词（display 为 0 视为容器没声明，等于编码尺寸、等于不裁），`decoder_d3d12.cpp` 只调它；`CropToDisplay` 反过来拒绝未 materialize 的借用瓦片，否则它会从空的 `pixels` 里 memcpy。回归也因此不再依赖一台能解 HEVC 的机器：`imageloader_borrow_policy_test` 钉住谓词矩阵（4K 与 1080p 都借、宽或高有 conformance window 都不借、非 transient 不借、未声明窗口视为不裁）与「先 materialize 再 crop」的顺序；`imageloader_decoded_tile_test` 钉住 `DecodedTile` 两种存储的账（`Bytes()` 取 stride×height 含行填充而非宽×高、`Data()` 指向正确、`Materialize()` 只拷一次且放掉 lease、owned 上调用是空操作、`ClearMeta()` 还 lease 但保留回收缓冲、借用瓦片销毁时归还）。这两组此前只能靠真设备上的 `decode_test`——而它在不声称 HEVC 的机器上整段跳过。
- **P3 回落分支的现场回执（本机已得／真机待补）**：`cs_5_1 → cs_5_0` 的回落规则有两只脚——「两种都能编时先试哪一个可被钉住」和「先试的那个编不过就换另一个」。后者只有一台拒绝 `cs_5_1` 的机器才演得到，前者可以先用**独立探针**在任意能建 D3D12 设备、但不必声称 HEVC 的机器上验完：`shader_profile_probe.cpp`（仓库外，`...\workspace\`，链 `src/decode/nv12_convert.cpp` 与 `d3d12 dxgi d3dcompiler dxguid`）把内嵌着色器原文抽出来，分别以 `cs_5_1` / `cs_5_0` 编译成两套 PSO，各 Dispatch 一次 4K，再与本仓库 `ConvertNv12ToRgba` 的输出逐字节比。**960M（FL 11_0，2026-12-31）**：两个 profile 都 `compile+pso OK`、都 Dispatch 成功，3840×2160 两条都是 `worst channel delta 0, 0 of 33177600 bytes differ`，FNV-1a 与 CPU 输出同为 `ce725ac0d2205006`；1920×1080 同理（`ec2d97e05efa3917`）。这两个哈希对应的是探针自己合成的 NV12 图案，**不要**拿去和真实解码帧的 `bd355551e739db71` 比。**仍待真机的部分**（本机 960M 的 9 个 profile 全是目录外 GUID、不声称 HEVC/AV1，`SupportsPixels(HEVC)` 恒假，转换着色器根本没有执行机会；UHD 630 验证机不在当前环境列表）：① `IMAGELOADER_D3D12_DECODE_HEVC=1 IMAGELOADER_D3D12_GPU_PROFILE=cs_5_0 IMAGELOADER_D3D12_TRACE=1 imageloader_hw_bench <4K 流> 3840 2160 20` 期望 TRACE 里出现 `gpu convert shader: cs_5_0`、`warm` 形态 FNV-1a 仍 `bd355551e739db71`；② 去掉 `GPU_PROFILE` 再跑一次，期望 `cs_5_1`（FL ≥ 11_1 时）且四条哈希与①相同；③ `imageloader_decode_test` 期望 `d3d12 pool: hits +N, misses +N, resident N B` 里 hits 自第二块起非零。
- **还没做的重叠**：`convert` 与下一块的解码仍在同一个 `mutex` 里（§7.2.4 的并发实测禁止跨提交并行），所以 4K 仍是「解一块、转一块、读一块」的直线。插件侧这一侧已经到地板：21~22 ms = `decode 3.7 + 回读 12（带宽）+ 一次行拷 4~5 + 池化残余 0.1`，再往下只剩「调用方按块流水」（一次既提交解码又交回上一块的结果），不在插件能力范围内。

### 7.3 CPU 解码范围

- JPEG baseline/progressive：libjpeg-turbo（JPEG baseline 在硬件不可用时也走此路径）
- JPEG 2000：OpenJPEG（已接，见 §7.3.3）；HTJ2K：OpenJPH（已接，整层解码 + 裁剪，见 §7.3.4；后续可评估 GPU Compute）
- JPEG XL：libjxl（VarDCT/Modular 统一解码，渐进预览见 13.4）
- AVIF：dav1d 解码 AV1 grid 单元与非 grid 单帧（已接）；HEIF：libde265 CPU 解码器（已接，LGPL-3.0，HEVC 专利许可策略见 §7.3.1）
- Deflate：zlib（系统库优先，否则 `third_party/zlib` 子模块静态链入）；LZW/PackBits：自研（`decoder_tiff_codecs.cpp`）；未压缩：直接视图/GPU 上传
- PNG 等其他格式：CPU 解码器，按格式矩阵分期支持（WebP 不在支持范围，见 §18.2 P2-4）
- 所有 CPU 解码器必须提供统一的输出规整层，保证与硬件路径在像素值/色彩转换上的验收容差内一致

#### 7.3.1 HEVC 的 CPU 兜底：libde265

- **选型**：libde265（LGPL-3.0），以子模块 `third_party/libde265` 钉在 `v1.1.3`，来自 `OpenMediaSource/libde265`（fork，符合“第三方优先在组织下 fork”）；CMake 选项 `IMAGELOADER_WITH_LIBDE265` 默认 ON，子模块缺失时只告警并降级（`HevcSoftwareDecoderAvailable()` 返 false，后端不注册）。只编译库本体：`ENABLE_SDL/ENABLE_DECODER/ENABLE_ENCODER/ENABLE_SHERLOCK265/ENABLE_INTERNAL_DEVELOPMENT_TOOLS/WITH_FUZZERS` 全部 OFF，`BUILD_SHARED_LIBS` 在该子目录内临时置 OFF，插件仍是唯一被共享出来的二进制。第三方源码不改，其转换告警在目标上用 `/w` 关掉而不是去“修”子模块。
- **为什么是它**：§7.2.2 的结论是硬件 HEVC 在本机不可验证（驱动收下提交却返回全 0），要保证 HEVC 永远可用就必须有软件解码；libde265 是纯解码、C API、单图（IDR）场景够用、许可证允许商用。dav1d（AV1）留到有 AV1 容器时再议。
- **落地**：`src/decode/decoder_hevc_cpu.*` 以 `Kind()=IVP_LOAD_BACKEND_CPU` 注册在 D3D12 之后（`BackendSet` 里排在硬件之后、CPU 之前生效），只声称 `IVP_LOAD_CODEC_HEVC`；每次调用新建 decoder context（不跨块共享，天然线程安全），`de265_security_limits.max_image_size_pixels` 按块声明几何的 4 倍封顶避免恶意流触发大分配；支持 4:0:0/4:2:0/4:2:2/4:4:4 与 8/10/12 bit，输出统一走 `WriteRgba16`，色彩矩阵与 D3D12 的 `nv12_convert.*` 同为 BT.709 limited→full（N-11e 之后两条路径逐字节一致，见 §7.2.5），像素可直接比对。
- **验证**：`tests/hevc_test.cpp` 用 `tests/data/hevc_still.265`（128×72，libx265 编码）与 ffmpeg 解出的 `hevc_still_yuv420.raw` 逐通道比对（期望值用同一套矩阵从平面重算，把“解码差异”和“色彩换算差异”分开）：两台机器上实测通道平均偏差 0.18~0.19、最大 1，即与 ffmpeg 的重建结果一致；另有三条否决用例（垃圾位流报错、声明几何大于图像即拒收，以及 AV1 能力按本构建是否有 dav1d 如实判定）。`decode_test` 也以同一夹具走完整 `PROBE`/`OPEN`/`READ_TILE`/`READ_VIEW` 链路（含只读 SPS 的无切片前缀拒收与畸形 SPS 拒绝）。`imageloader_isobmff_test` 用同一夹具构造 HEIF 直图/grid 做逐通道与 alpha 检查。
- **容器接入**：裸 HEVC（`.265/.hevc`，Annex B）单图已落地：SPS/PPS 解析拆到始终编译的 `src/parser/hevc_headers.*`（不依赖 D3D/DXVA，`hevc_parser.*` 仅在 D3D12 构建保留并复用同一套头解析），`src/format_hevc.*` 以 `IVP_LOAD_CONTAINER_UNKNOWN` + `IVP_LOAD_CODEC_HEVC`、单块/无随机访问标志暴露未压缩块；`PROBE`/`OPEN` 只在有界前缀（1 MiB）里找 SPS，不读整文件、不解像素；`DecodeTile` 整文件读入后经 `BackendSet::DecodePixels(HEVC)` 解码，像素预算超限或文件超过 `kMaxSingleImageBytes` 返回 `OUT_OF_MEMORY`（会话层对单块超预算回报 `NEEDS_PRETILE`）。8 位 SPS 报 `RGBA8`，>8 位报 `RGBA16`。HEIF/AVIF 容器解析已落地（§13.5）。许可证方面 LGPL-3.0 静态链入，发布时需按 LGPL 提供可替换/重链接途径，并入 P3 的 LICENSE 汇总。

#### 7.3.2 AV1 的 CPU 兜底：dav1d

- **选型**：dav1d（BSD-2，AV1 专利授权另见上游 `doc/PATENTS`），以子模块 `third_party/dav1d` 钉在 `1.5.5`；dav1d 是 meson 工程，`scripts/build_dav1d.cmake` 是 CMake 入口（`cmake -P` 运行，内部驱动 meson + ninja），用 `--vsenv --default-library=static --buildtype=release -Db_vscrt=mt -Denable_asm=<true|false>` 构建静态库到 `build-dav1d/prefix`（缺 nasm 时关汇编）。也可以配置时加 `-DIMAGELOADER_BUILD_DAV1D=ON` 由主工程在 configure 阶段补建。CMake 选项 `IMAGELOADER_WITH_DAV1D` 默认 ON，通过 `DAV1D_ROOT` 或默认前缀查找头/库；找不到时只告警，AVIF 直接返回 `UNSUPPORTED`，不留半链接状态。
- **落地**：`src/decode/decoder_dav1d.*` 以 `Kind()=IVP_LOAD_BACKEND_CPU` 注册在 HEVC CPU 后端之后，只声称 `IVP_LOAD_CODEC_AV1`；每次解码新建 dav1d context（线程安全），支持 4:0:0/4:2:0/4:2:2/4:4:4 与 8/10/12 bit，输出 `RGBA8`/`RGBA16`，色彩矩阵支持 BT.601/BT.709/BT.2020-NCL 与 identity，limited/full range 分开换算。序列头未标注矩阵时按 BT.601 处理，与 ffmpeg/常见未标记静图一致。
- **验证**：`tests/isobmff_test.cpp` 使用 `tests/data/avif_still.avif`（ffmpeg/libaom 生成，64×48 四色块）与 `tests/data/avif_grid_alpha.avif`（2×2 grid，4 个 AV1 cell 经 `idat` grid 载荷拼合，alpha 为独立 grid item）验证 `PROBE`/`OPEN`、像素容差、grid tile 映射、alpha 合并与越界/畸形输入拒绝。

#### 7.3.3 JPEG 2000 的 CPU 路径：OpenJPEG

- **选型**：OpenJPEG（BSD-2），子模块 `third_party/openjpeg` 钉在 `v2.5.3`（`210a8a5`），**直接引用上游 `uclouvain/openjpeg`、不 fork**（用户明确要求的例外：库本体无本地改动，fork 只增加同步成本）。CMake 选项 `IMAGELOADER_WITH_OPENJPEG` 默认 ON，子模块缺失只告警（`Jpeg2000SoftwareDecoderAvailable()` 返 false，后端不注册，`DecodeTile` 回到明确 `UNSUPPORTED`）。
- **为什么是它**：Part 1 参考实现、C API、`opj_get_decoded_tile` + `opj_set_decoded_resolution_factor` 正好对应本仓库“单 tile + DWT 层级”的块语义；HTJ2K（Part 15）另用 OpenJPH，OpenJPEG 后端不声称 `IVP_LOAD_CODEC_HTJ2K`。
- **单 tile 语义（踩过的坑）**：`opj_decode` 面向整幅图——它会按 `SIZ` 建出完整 grid 并把没数据的 tile 留空，返回的 `image` 尺寸恒为整幅（实测 256×192 的码流取一个 64×64 tile 得到 256×192），对“块 = 一个 tile”的契约是错的。改用 `opj_get_decoded_tile(codec, stream, image, tile_index)`，它按 `Isot` 定位 tile 并把 `image` 的引用网格与各分量 `w/h` 收缩到该 tile（含 `factor` 折算）。因此 `DecodeBlockRequest` 新增两个 wavelet 专用字段：`resolution_reduction`（= 层索引 r，`2^r`）与 `tile_index`（容器全局 `Isot`），由 `format_jpeg2000` 在 `DecodeTile` 里填。
- **喂给后端的字节**：不把整条码流交给解码器，而是“原主头（`codestream_offset` 到第一个 `SOT`）+ 该 tile 的全部 tile-part + `EOC`”拼成一条迷你码流（`TileSpan` 已保证同一 tile 的 tile-part 连续）。这样每块只读自己的字节区间，`source_bytes` 随层变粗而下降（`j2k_still.jp2` 的 level 3 明显小于 level 0），大图不会因逐块解码反复读主头之外的数据。
- **输出规整**：分量数 1/2/3/4 分别按灰度、灰度+alpha、RGB、RGBA 解释，>4 或 `prec` 为 0/>16 明确拒收；MCT/ICT/RCT 由 OpenJPEG 在 `opj_get_decoded_tile` 内反变换，颜色分量出来就是 RGB；子采样分量（4:2:0/4:2:2 的色度或 alpha）按比例最近邻上采样到参考分量网格（`MapIndex`）；有符号分量加回 DC 偏移后按位深归一化到 16 位（`ComponentToSixteen`），再经 `WriteRgba16` 写成请求的 `RGBA8`/`RGBA16`。
- **内存流**：`opj_stream` 走内存回调（`StreamRead`/`StreamSkip(OPJ_OFF_T)`/`StreamSeek`），不落盘、不共享文件句柄；`opj_stream_set_user_data_length` 给出真实长度，越界读取由 OpenJPEG 自己判失败。codec/stream/image 全部 RAII 释放，错误文本带 tile 索引。
- **构建集成（踩过的坑）**：直接 `add_subdirectory` 会让 OpenJPEG 的 `check_include_file` 在本机卡在 try_compile 的链接阶段（`link.exe` 长时间烧 CPU）。解决方式是临时 `set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)`（探测只编译不链接），前后成对设置并恢复；`BUILD_CODEC/JPIP/JPWL/ARCHIVE/THIRDPARTY/DOC/TESTING` 与 `BUILD_SHARED_LIBS` 用 cache 变量 FORCE（避免被 `option()` 清掉、也避免 CMP0077 的 dev warning）；OpenJPEG 2.5 的 include 是目录级而非 target `PUBLIC`，需显式加 `third_party/openjpeg/src/lib/openjp2` 与 `build/openjpeg/src/lib/openjp2`；定义 `OPJ_STATIC`、链接 `openjp2`，MSVC 下对该目标加 `/w`（第三方源码告警不修）。**本机 `git clone` 走 HTTPS 拉这个包会卡在 objects 传输 0 字节，SSH 443 可用**，与 `origin` 同通道。
- **验证**：`tests/jpeg2000_test.cpp` 新增 `TestDecode16Bit`（`j2k_rgb16.jp2` 的 12 个 32×32 tile 拼成 128×96，与 ffmpeg `-pix_fmt rgb48be` 的 `tests/data/j2k_rgb16_rgb48.raw` 逐通道比对，容差 max ≤ 2）与 `TestDecodeLevels`（level 0 尺寸与重复解码一致、level 3 tile 在 8×8 上解码且读入字节少于 level 0、最粗层每 tile 收缩到 1×1 仍可解）。CPU-only 构建 `ctest` 5/5。

#### 7.3.4 HTJ2K 的 CPU 路径：OpenJPH（整层解码 + 裁剪）

- **选型**：OpenJPH（BSD-2），子模块 `third_party/openjph` 钉在 `0.33.0`（`345a8bc`，含 CVE-2026-111151 修复），同样**直接引用上游 `aous72/OpenJPH`、不 fork**；CMake 选项 `IMAGELOADER_WITH_OPENJPH` 默认 ON，子模块缺失只告警（`Htj2kSoftwareDecoderAvailable()` 返 false，后端不注册，HT 码流的 `DecodeTile` 明确 `UNSUPPORTED`）。Part 15 的 HT 块编码 OpenJPEG 解不了（`j2k_dec` 只认 Part 1 块编码），所以必须另接一个库，而不是复用 §7.3.3 的后端。
- **能力边界（A 方案）**：OpenJPH 的公共 API 只有 `read_headers → restrict_input_resolution(skip_data, skip_recon) → set_planar → create → pull(comp) → close`，**没有 tile 或 ROI 选择**；实测把“主头 + 单 tile 的 tile-part + `EOC`”喂给解码器会报 `ojph error 0x00030092 ... error reading from file`（它要求码流里所有 tile 都在）。因此本仓库的 HT 路径是**整层解码 + 适配器裁剪**：
  - `DecodeTile(level, tx, ty)` 先按 `level` 让后端重建该分辨率层的整幅缩小图（`restrict_input_resolution(r, r)`，即 packet 数据也跳过更细的层），首次解码后按 `(level, format)` 缓存在适配器里（`HtLevelImage`，`std::mutex` 保护，换层即替换），同层其余 tile 直接从缓存裁剪。
  - 裁剪按 `x0 = tx*tile_width`、`y0 = ty*tile_height` 与层的真实宽高取值，边缘 tile 用 `want_w/want_h` 收敛，输出恒为目标尺寸，不补黑边。
  - 预算口径从“tile”抬到“层”：层像素数 > `max_pixels`（默认 `kDefaultMaxTilePixels` 64 M）或 `codestream_size > kMaxSingleImageBytes`（512 MiB）时直接 `OUT_OF_MEMORY`，由会话层映射成 `NEEDS_PRETILE`；**不做静默整幅解码**。代价是 HT 源在很粗的层上仍要付一次整层解码，`source_bytes` 也按整条码流计（这一点与 Part 1 的逐 tile 迷你码流不同，文档口径已按此改写）。
- **输出规整**：OpenJPH 只做小波反变换与分量交织，颜色解释仍在本仓库：分量 1/2/3/4 = 灰度、灰度+alpha、RGB、RGBA，>4 或位深 0/>16 拒收；要求各分量与参考网格同尺寸（即 4:4:4），子采样 HT 码流明确报“只支持 4:4:4”；可逆路径下 OpenJPH 对无符号分量已做 DC 电平搬移（`ojph_tile.cpp` 里 `-2^(depth-1)`），故只对 `is_signed` 分量补回偏移，再按位深归一化到 16 位（`ValueToSixteen`，与非 HT 路径同一网格）后 `WriteRgba16`。
- **构建集成**：`third_party/openjph` 自带 CMake，`add_subdirectory` + `target_link_libraries(imageloader_core PRIVATE openjph)`，PUBLIC include 由 target 给出（`ojph_codestream.h` 等可直接包含）；关掉 `OJPH_BUILD_EXECUTABLES/OJPH_ENABLE_TIFF_SUPPORT/OJPH_BUILD_TESTS/OJPH_BUILD_FUZZER/OJPH_BUILD_STREAM_EXPAND`，`BUILD_SHARED_LIBS` 与 OpenJPEG 一样用 cache FORCE 强制 OFF，`CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY` 前后成对设置/恢复，MSVC 对该目标 `/w`，定义 `IMAGELOADER_HAVE_OPENJPH`。`ojph::set_message_level(OJPH_MSG_NO_MSG)` 屏蔽库自身打印，错误仍以 `std::exception` 抛回并转成 `IVP_STATUS_PLUGIN_ERROR`。
- **夹具与验证**：`tests/data/j2k_ht.jph`（裸 codestream，`FF4F FF51` 起、Rsiz 0x4000、256×192、tile 64、6 级分解、可逆 5/3、`colour_trans`）由 OpenJPH `ojph_compress` 从 ffmpeg `testsrc2` 的 PPM 压出，`tests/data/j2k_ht_rgb8.raw` 是同一画面的原始 RGB8。`tests/jpeg2000_test.cpp` 的 `TestHtJ2k` 钉住：头解析（`ht`、几何、7 层）、level0 的 12 个 tile 拼回整幅后与源逐通道**完全一致**（可逆变换，容差 0）、level2 tile 尺寸、以及“tile 预算装得下、层预算装不下”时必须 `OUT_OF_MEMORY` 且带诊断。CPU-only 与 D3D12 两套构建 `ctest` 均全绿。

## 8. 视口渲染管线

`READ_VIEW` 是正常查看的主路径：输入源图上的视口矩形与目标显示尺寸，输出一张已经按显示尺寸采样好的视口图像。

### 8.1 请求与坐标语义

- `src_x/src_y/src_width/src_height` 是 level 0 源图像素坐标（可为小数）；输出像素中心按 `src` 映射，像素中心约定为 `(x+0.5, y+0.5)`。
- 变换顺序：先水平/垂直翻转，再绕视口中心顺时针旋转 `rotation`（0/90/180/270）。
- 视口超出源图边界时，越界区域填透明黑（alpha=0），元数据置 `OUT_OF_BOUNDS`；宿主负责窗口裁剪。
- 默认返回 `dst_width × dst_height` 的目标尺寸图像，插件完成几何采样与必要格式转换。
- 放大（`dst` 大于源视口对应像素）时：
  - 默认按 `filter` 做上采样到目标尺寸；`ALLOW_UPSCALE` 关闭时返回 `IVP_STATUS_UNSUPPORTED` 或按 `NATIVE_CROP` 语义处理
  - 设置 `NATIVE_CROP` 时返回视口对应的 1:1 源像素裁剪（不放大），输出实际宽高由插件回填，宿主显示时再放大或交给 `imagegl-plugin` 做增强
- 输出格式由 `format` 指定；`UNKNOWN` 时插件选择宿主友好的默认值（首版建议 BGRA8/RGBA8，具体与宿主协商）。YUV 硬件解码结果在 GPU shader 内转 RGB，不把 NV12/P010 直接暴露给宿主显示路径，除非宿主显式请求。

### 8.2 金字塔选层

令目标缩放比 `s = dst_width / (src_width 映射到 level 0 的像素宽)`（旋转 90/270 时交换宽高），层 `L` 的分辨率系数为 `f_L = level_width / level0_width`：

1. 选择满足 `f_L >= s` 的最小层（即最接近目标分辨率、但不低于目标分辨率的层），避免无谓读取高分辨率层
2. 若 `s` 大于 1（放大），主层为 level 0；`ALLOW_UPSCALE` 与 `NATIVE_CROP` 决定是否在插件内上采样
3. 若没有原生金字塔或没有合适层，落入 8.6 降级策略
4. 相邻层切换区域使用混合采样（两相邻层各采样一次后按比例混合）或带滞回的层选择，减少缩放过程中的跳变；混合层需要两层都覆盖视口的瓦片，预取阶段优先补齐
5. `DRAFT` 例外（§8.5）：在放大倍数 ≤ 2 的前提下允许比规则 1 再粗一层，结果置 `APPROXIMATE`；`NORMAL/HIGH` 永不使用这一放宽

### 8.3 瓦片覆盖与滤波边缘

- 把源视口变换到主层坐标，求与视口相交的瓦片集合；只取这些瓦片，不扫描整层
- 滤波核需要额外源像素边缘：bilinear 1 px、bicubic 2 px、Lanczos3 3 px（按主层像素计）；覆盖集合包含边缘余量，跨瓦片采样不会出现接缝
- 边缘瓦片按真实宽高处理；超出图像边界的采样按 clamp/透明规则处理，不在瓦片内部补黑边
- 多块拼接的坐标映射在 GPU 上按统一视口变换完成，不依赖宿主拼接；瓦片缓存键仍为 `(level, tx, ty)`，相邻视口/缩放共享已解码纹理

### 8.4 GPU 合成、采样与回读

```text
选层/覆盖集合
  -> 查 GPU 纹理缓存（未命中则解码并上传/停留在 surface）
  -> 视口渲染目标（dst 尺寸或 NATIVE_CROP 尺寸）
       片元着色器：YUV/RGB 采样 + 色彩/传递函数转换 + 滤波缩放 + 翻转/旋转
  -> 输出格式打包
  -> staging 回读至共享内存槽位（fence 等待完成）
  -> 返回 [0] 像素 + [1] IvpLoadViewInfo
```

- 缩小（`s < 1`）优先使用 AREA/盒式或等价抗混叠滤波，或按层采样避免混叠；上采样用 BILINEAR/BICUBIC，HIGH 可用 LANCZOS3
- 默认滤镜 `AUTO`：缩小选抗混叠核，上采样选 bicubic/bilinear；DRAFT 可用 NEAREST 快速出图
- 合成结果不长期缓存（视口随平移变化），但底层瓦片纹理/回读缓存复用；可选对完全相同的 `(view_id 之外请求参数)` 做短期结果复用，非首版必需
- 回读必须等 GPU fence 完成后再返回，避免宿主读到半帧；回读带宽与 staging 池计入内存预算
- 输出像素超过缓冲容量、单实例输出上限或共享槽位范围时返回 `IVP_STATUS_OUT_OF_MEMORY`，不截断

#### 8.4.1 已落地范围：NEAREST、BILINEAR 与 AREA 的 GPU 合成（`src/decode/view_compose.*`）

落地的是上面这条链路的一个**窄口径子集**，不是全部：

- **只声称 NEAREST、BILINEAR 与 AREA，且不接相邻层混合**。NEAREST 的结果就是一个 texel 的拷贝，GPU 输出可与 CPU **逐字节相等**。BILINEAR 复刻 CPU 的四抽头 alpha 加权归一核（`SampleGrid`：`Σ(rgb·w·a) / Σ(w·a)`，抽头由 `sx-0.5` 定权、按层边界 clamp），因此**不用硬件 sampler 的线性滤波**——sampler 不做那个除法，含透明像素处必然不等。BILINEAR 在采样点正落在 texel 中心时退化成拷贝（1:1 平移，即 `AUTO` 选它的场景），逐字节相同；其余位置受"CPU double / GPU float"影响理论上可差 1 个码值，当前夹具实测 0。AREA 复刻 `SampleArea` 的盒式核：`x0 = sx - fw/2`、`x1 = sx + fw/2`，抽头范围按层边界 clamp（`floor(x0)`..`ceil(x1)`），只有首/末行与首/末列带部分重叠权重（`min(x1, ix+1) - max(x0, ix)`），中间恒 1.0，累加用 `w·a` 且除的是 `Σ(w·a)`，**输出 alpha 是覆盖度** `Σ(w·a)/total` 而不是 1——盒式核越过层边缘时按真实覆盖率淡出。BICUBIC/LANCZOS3 由 `PlanView` 折算成 AREA（缩）或 BILINEAR（放）后走同一批核，GPU 侧不需要另写。
- **AREA 必须镜像 CPU 的取样门**：`SampleGrid` 只在 `filter == AREA && (fw_x > 1 || fw_y > 1) && ceil(min(fw, 64)) <= 32` 时才进盒式核，其余形状落到它的 bilinear 分支。GPU 侧的 `Supported` 抄同一条件并在不满足时拒绝，否则两边会分叉（GPU 算盒式、CPU 算线性）而不是变快。
- **抽头可越过覆盖区域，但不许改 margin**：AREA 的抽头最多伸出视线矩形 `fw/2`（≤ 32 像素上限的一半），而覆盖集合只带 2 像素 margin。这不需要补：CPU 的 `LevelGrid` 也只用同一批 `tiles`，缺席瓦片在两侧都按 0 权重掉，所以"区域外即无贡献"在两侧一致。
- **为什么补 BILINEAR 才有主场景**：`AUTO` 在 1:1 选的是 BILINEAR（不是 NEAREST，见 §8.2），所以只声称 NEAREST 的落地实际只服务 `DRAFT` 与宿主显式要 `NEAREST` 的视口；补上 BILINEAR，"100% 平移"才真正走 GPU。AREA 补的是另一半主场景——缩小（缩略图、全局视图），那一侧 CPU 核按抽头数线性变慢，是这条路径上收益最大的一档。
- **量化两步走**：CPU 核先量化到 16 位，RGBA8 写出时 `>>8` 丢掉低字节，所以着色器同样做 `min(65535, floor(v·65535+0.5)) >> 8`。直接 `round(v·255)` 的阈值与它差一丝，会在插值像素上与 CPU 分叉。
- **一次提交等待一次**：上传→dispatch→回读串在同一 DIRECT 队列，状态转换用 barrier 串起来，末尾一个 fence 等待覆盖三段。探针分三次等待时额外付了约 2 ms，落地版不再付。
- **不上纹理 LRU**：每帧重传覆盖区域的瓦片（方案 B：硬件瓦片不入缓存），这是 §9 里 GPU 纹理缓存至今不落地的同一决定在视口侧的体现。
- **成本模型按滤镜分档先否决**：NEAREST 取 4.7 ns/像素（实测 1:1 4K 39 ms / 8.3 Mpx），BILINEAR 取 40 ns/像素（实测 4K 1:1 45.7 ns、2048² 35 ns），AREA 按抽头数计 `min(fw_x·fw_y, 4096) × 10 ns/抽头`（实测 9–10 ns：一次乘加 + 一次游标步进）——对比"（覆盖字节 + 输出字节）/ 2.5 GB/s + 1.5 ms 固定开销"，估不准时按 CPU 走。前两轮这两个系数是有意取低的（估低了只是这一帧留在 CPU，是安全的错向），但 4K 实测发现低到 2.5× 时就已经不是保守、而是把 GPU 本该赢的帧判给 CPU，于是按实测改了；NEAREST 那档（4.7）与实测吻合，没动。`IMAGELOADER_D3D12_GPU_VIEW=0` 可整条关掉，`IMAGELOADER_D3D12_GPU_VIEW_MAX_MB`（默认 256）限 atlas 尺寸，超了本帧回 CPU。深缩时覆盖区域可能整幅铺满（8192² ≈ 268 MB 恰好顶到默认预算，4K 整幅的 24.9 MB 则很宽松），那种帧会按预算回 CPU。
- **自己的设备**：这条路径不能在 `GpuContext` 上跑——那个上下文的设备只为一件事存在，就是要 `ID3D12VideoDevice`，而"能解视频的卡"并不等于"这台机器有卡"（开发机 960M 上 9 个 profile 全是目录外 GUID，`SupportsPixels(HEVC)` 恒假）。所以 `view_compose` 自建一个 headless 渲染设备，首次使用创建、设备丢失后丢弃、下一帧重建。
- **失败即回退**：瓦片没到齐、有借用（write-combined 回读）瓦片、设备移除、分配失败、shader 编译失败——一律回 CPU 核，宿主看不到错误；`view_compose::GetStats()` 记录 `frames`/`fallbacks`/`error` 供测试与 bench 读取，`IMAGELOADER_D3D12_TRACE=1` 时每次跳过都打一行原因（含输出尺寸、滤镜与覆盖字节）。

实测（GTX 960M，`cs_5_0`，D3D12 交付配置）：

| 场景 | CPU 核 | GPU 合成 | 判据 |
|---|---|---|---|
| 1:1 2048×2048 NEAREST（仓库内 `decode_test` 稳态） | ≈19.6 ms（4.7 ns/px 模型） | **11.7–12.3 ms** | 逐字节相同（memcmp） |
| 1:1 3840×2160 NEAREST（仓库外探针，分三段等待） | 39.1 ms | 20.1 ms（upload 5.6 / dispatch 1.3 / copy 6.0 / map 4.9） | 逐字节相同 |
| 1:1 2048×2048 BILINEAR（`decode_test`，整帧含解码） | 198.9 ms | **52.5 ms**（合成段 11.9 ms） | 逐字节相同 |
| 3×1 RGBA → 512×512 BILINEAR 放大（含 alpha，`decode_test`） | 14.8 ms | **2.1 ms** | 逐字节相同（171 个 alpha 级） |
| 2048×2048 → 512×512 AREA（4×4 盒，`decode_test`，整帧含解码） | 77.4 ms | **46.3 ms**（合成段约 30 ms） | 逐字节相同（worst 0 / 0 字节差） |
| 3840×2160 → 960×540 AREA（4×4 盒，`bench --compose`，整帧含解码） | 146.4–147.9 ms | **78.0–83.6 ms** | worst 1 / 2312 字节差（2.07 Mpx） |
| 3840×2160 → 480×270 / 240×135 / 120×68 AREA（8×8 / 16×16 / 32×32 盒，同一命令） | 135.6 / 132.3 / 135.5 ms | **80.0 / 82.6 / 82.6 ms** | 8×8 逐字节相同，16×16 与 32×32 各 worst 1 |
| 3840×2160 1:1 BILINEAR（`bench --compose 3840x2160`，整帧含解码） | 378.9 ms | **92.1 ms** | 逐字节相同（worst 0 / 0 字节差） |
| 3840×2160 1:1 BILINEAR **稳态**（`--compose-cache --compose-reps 5`，采样段） | 310.2–316.2 ms | **23.3–27.2 ms（≈12–13×）** | 逐字节相同（worst 0 / 0 字节差；三次 11.5 / 12.6 / 13.6×） |
| 原图 3840×2160，1:1 窗口 **3840×2160**（`--compose-crop`，稳态） | 311.3 ms | **23.1 ms（13.5×）** | 逐字节相同 |
| 同上，1:1 窗口 **3200×1800** | 218.6 ms | **17.4 ms（12.6×）** | 逐字节相同 |
| 同上，1:1 窗口 **2560×1440** | 139.9 ms | **13.2 ms（10.6×）** | 逐字节相同 |
| 同上，1:1 窗口 **1920×1080** | 78.8 ms | **7.4 ms（10.7×）** | 逐字节相同 |
| 同上，1:1 窗口 **1280×720** | 35.5 ms | **3.8 ms（9.2×）** | 逐字节相同 |
| 同上，1:1 窗口 **640×360 / 960×540** | 9.0 / 20.0 ms | **1.2 / 2.4 ms** | 逐字节相同 |
| 3840×2160 → 960×540 AREA **稳态**（同上，3 帧中位，采样段） | 76.4–77.2 ms | **12.9–13.9 ms（≈6×）** | worst 1 / 2312 字节差（展布 CPU 75.6–77.1 / GPU 12.7–14.7） |
| 2× 缩小 BILINEAR 3840×2160（探针） | 292.5 ms | 9.9 ms | 探针数字，非落地核 |

结论与边界：1:1 上 NEAREST 约 2×；BILINEAR 的采样核从 147 ms 降到 11.9 ms（2048² 口径，整帧含解码则是 198.9 → 52.5 ms），4K 1:1 整帧是 378.9 → 92.1 ms；AREA 的盒式核把 2048²→512² 的整帧从 77.4 压到 46.3 ms、把 4K→960×540 从 146.4 压到 78.0 ms、4K→480×270 从 135.2 压到 82.1 ms。三条 4K 行都是 `imageloader_bench --width 3840 --height 2160 --compose WxH[,WxH..]` 量的，是 ≥4K 口径的唯一证据。

这些数字还校准了 `WorthIt` 的两个系数：整幅缩到 4K 时 CPU 侧采样成本约等于"源像素数 × 每抽头 10 ns"，与输出尺寸无关（8.29 M 抽头换成 144/540 行都一样），4×4 与 8×8 两档实测 10.4 / 9.0 ns/抽头；BILINEAR 在 4K 1:1 是 378.9 ms / 8.3 Mpx = 45.7 ns/像素、在 2048² 是 35 ns。原先按 4 ns/抽头与 30 ns/像素 定价（有意往"留在 CPU"偏），实测发现低估了 2.5×，已经把这两个系数改成 **10 ns/抽头 / 40 ns/像素**——低估到这个程度不再是保守，而是把本该 GPU 赢的帧判给 CPU。整帧数字里解码约占 60 ms（两侧都要付：135 张 256² 瓦片、24.9 MB 未压缩 TIFF），所以采样段的真实收益比整帧对比更大。同一命令重复跑，GPU 侧有 ±6 ms 波动（78.0 / 83.6），CPU 侧基本稳定（146–148 ms）；改系数前后 4K 的判定不变（都是接手，0 回退）。

`--compose` 支持逗号列表，作用是把抽头锥度一次量完：4×4 / 8×8 / 16×16 / 32×32 四档 CPU 是 143.2 / 135.6 / 132.3 / 135.5 ms，GPU 是 91.0 / 80.0 / 82.6 / 82.6 ms，**比值稳定在 1.6×，与缩小倍数无关**。原因在成本结构而不在实现：整幅缩小时 CPU 的总抽头数恒等于源像素数（抽头更多意味着输出更小，两者抵消），GPU 侧也恒要整幅上传一次，于是两侧都只随源幅面变化。这也说明本项的收益是**有上界的**——采样段本身是 ≈6× 级（稳态实测 4K→960×540 为 77 → 12.9 ms），整帧被两侧共担的那 60 ms 解码稀释成 1.6×；想让整帧比率再上去，要动的是解码而不是采样。反过来说，`WorthIt` 按"源像素 × 抽头单价"定价在结构上是对的：判据只该看这幅图在视口里要碰多少源像素，不必关心用户缩得多深。

表里 4K 的 BILINEAR 探针行（2× 缩小）不是落地着色器：探针那版没做 alpha 归一，只用来判"值不值得做"。三个落地核在 float32 下与 CPU 的 double 一致到码值以内：2048² 与含 alpha 的夹具、4K 的 8×8 盒与 4K 1:1 实测 0 字节差，4K 的 4×4 盒 worst 1（2.07 Mpx 里 2312 字节），测试仍按"worst ≤ 1"留一格余量并打印实测值。

**稳态口径才是用来判回归的那个数。** 上面的整帧数字都含解码（约 60 ms，两侧共担），比值被压到 1.6×；把瓦片缓存打开、丢掉一帧暖机（`--compose-cache`）并取多帧中位（`--compose-reps N`）之后，剩下要量的是采样段本身：4K 1:1 是 **310–316 ms → 23–27 ms（≈12–13×）**，4K→960×540 的 4×4 盒是 **76–77 ms → 12.9–13.9 ms（≈6×）**。GPU 侧有跑间漂移：1:1 三次分别是 23.3 / 24.6 / 27.2 ms（11.5 / 12.6 / 13.6×），CPU 侧稳定在 310–316 ms，所以这档只能说 ≈12–13×，不要拿单次数字比。

**契约 4 起 `IvpLoadViewInfo.decode_us` 把这件事拆开上报**，判据不必再靠"整帧减掉估出来的 60 ms"：`decode_us` 是取瓦片阶段（缓存查找 + 命中/未命中的读取与解码）的**实际耗时**，跨线程池是墙钟而不是线程时间之和；`elapsed_us - decode_us` 就是采样、混合与装配。4K 实测（`bench --compose`，同一份 24.9 MB 未压缩 TIFF）：

| 场景 | CPU 解码 + 采样 | GPU 解码 + 采样 |
|---|---|---|
| 1:1 冷 | 65.7 + 317.0 ms | 65.7 + 30.9 ms |
| 1:1 稳态（缓存命中） | 0.2 + 310.0 ms | 0.7 + 23.9 ms |
| 4K→960×540 冷（4×4 盒） | 62.7 + 84.2 ms | 62.5 + 16.4 ms |
| 4K→960×540 稳态 | 0.2 + 77.1 ms | 0.1 + 12.8 ms |

由此得三个结论。① 解码在这份源上稳定是 **62–66 ms**、两侧几乎完全一样（都走同一个 CPU 解码器），它就是整帧对比里那段共同固定成本，把它减掉后采样段 1:1 是 ≈13×、缩小帧是 5–6×。② `decode_us` 在稳态下掉到 **0.1–0.7 ms**，说明"缓存命中"确实便宜到位——反过来说，方案 B 允许的重复解码一旦发生，账面上会立刻在这 60 ms 那栏显形，这一栏就是它的度量。③ 1:1 的采样段比缩小帧高，因为 1:1 没有抽头锥度：CPU 侧退化成逐像素全量遍历，GPU 侧每帧仍只搬一遍字节；23.9 ms 搬 66 MB（33 MB 上传 + 33 MB 回读）折 2.8 GB/s，与模型里的 2.5 GB/s 相符——**1:1 这一档 GPU 是搬字节的，采样本身几乎免费**，天花板由显存带宽决定，继续压采样核不会再快。

对照 §15 的目标（"缩放/平移缓存命中帧：合成 + 回读 p95 ≤ 16 ms，4K 视口"）：这条目标写的视口是 **4K 窗口**，也就是 33.2 MB 一帧。按窗口量一遍之后，结论要分开讲：**目标是按窗口大小算的，不是按图的大小**。`--compose-crop` 在同一份 4K 源上把 1:1 窗口从 640×360 扫到 3840×2160，GPU 稳态（5 帧中位）是：

| 1:1 窗口 | 帧字节 | GPU | 搬运模型预测 | 残差 |
|---|---|---|---|---|
| 640×360 | 0.92 MB | 1.23 ms | 2.05 ms | −0.82 |
| 960×540 | 2.07 MB | 2.43 ms | 2.84 ms | −0.41 |
| 1280×720 | 3.69 MB | 3.84 ms | 3.94 ms | −0.10 |
| 1920×1080 | 8.29 MB | 7.39 ms | 7.08 ms | +0.31 |
| 2560×1440 | 14.75 MB | 13.21 ms | 11.49 ms | +1.72 |
| 3200×1800 | 23.04 MB | 17.42 ms | 17.15 ms | +0.27 |
| 3840×2160 | 33.18 MB | 23.10 ms | 24.07 ms | −0.97 |

最小二乘拟合出来的就是一条纯搬运直线（CPU 侧同口径 9.0 / 20.0 / 35.5 / 78.8 / 139.9 / 218.6 / 311.3 ms）：

```
t_gpu ≈ 2 × frame_bytes / 2.9 GB/s + 1.42 ms      （斜率 0.683 ms/MB，残差 ±1.7 ms）
```

`2 ×` 是一帧上传加一帧回读，2.9 GB/s 是七点拟合出来的等效带宽，1.42 ms 是 dispatch、barrier 与 map 的固定开销。据此：**1440p 及更小窗口（≤14.7 MB）达标（13.2 ms），1080p 窗口 7.4 ms 有一倍余量；只有 4K 窗口（33.2 MB）不达标，23.1 ms 对 16 ms，差在 4.1 GB/s 这条带宽线**。这条结论与采样核无关——1:1 的 GPU 侧采样几乎免费，时间是纯搬字节。

`WorthIt` 里的两个搬运常量是**按不比拟合更乐观**的取法定的：仍用 2.5 GB/s / 1.5 ms，而拟合值是 2.9 GB/s / 1.42 ms，两者差约 15%，落在线上两侧的帧本来也差不多一样快。小窗口那三行的残差为负（模型预测比实测慢），方向同样是把帧判给 CPU——都是安全方向。

于是"减少搬运量"这条路上能动的只有两处，而且都只能省掉 `2 ×` 里的一半：

- **省上传**：覆盖区域每帧重传是方案 B（硬件瓦片不入缓存）的直接后果（§8.4.1 上面那条"不上纹理 LRU"）。要让 1:1 平移帧不再上传，就得让 atlas 跨帧常驻（即 GPU 纹理 LRU，已按方案 B 否掉）——省下 33 MB，4K 窗口落到 ≈13.7 ms。
- **省回读**：交付走共享区、由宿主直接在 GPU 侧消费，或只回读真正变化的区域。前者要宿主与契约一起改（当前契约里 `READ_VIEW` 的产物就是 CPU 可见的 `dst`）；后者对整窗重绘没有收益（平移一屏，几乎每个像素都变），只对"窗口内局部变化"（滚动条拖动、图层叠加）有用。

两处都只省一半，所以两条都做才刚好够 4K 窗口；单独任何一条也只是从 23.4 变成 ≈13.7。**先不做的理由是收益与代价不成比例**：省上传要推翻已定的方案 B，省回读要改契约与宿主。换机复测时同样先量带宽（`--compose-crop` 扫窗口），不要先看核。

**一个顺带查出来的正确性缺陷（本轮修掉）**：`Compose` 把 `rect` 先减掉 `region_x/region_y` 再交给着色器，而着色器的 `Tap()` 与"采样点落在 texel 中心"那条拷贝分支又各减一次——**区域原点被减了两遍**。表现是裁切视图左边 `region_x` 个 texel 被写成透明黑、其余部分整体右移同样的量。整幅视图（`region_x == 0`）和随机小窗（成本模型判给 CPU）都不经过这条路径，所以一直没暴露；`--compose-crop` 一加上去立刻显形：1792×2160 裁切 4 410 737 字节差、worst 255。修法是让着色器统一在**层坐标**里工作（`rect` 传 `lx0/ly0` 原值），区域原点只在 `Tap()` 里减一次。修完全部裁切项 0 字节差。

注意测试图样的周期性会把这类错误藏起来：bench 合成图的像素是 `x`、`y` 各按 256 取模的函数（周期 256），所以"整瓦片数"的位移肉眼与 memcmp 都看不出来——上面 1792×2160（原点距瓦片边界 256 的整数倍）的位移恰好不可见，只有 1920×1080（原点 960，距瓦片边界 192）才把它抓出来。因此 `--compose-crop` 的固定项要选原点不落在瓦片整数倍上的尺寸，不要全部用 2 的幂。


#### 8.4.2 已否决：让着色器直写 CPU 可见显存（方案 C）

§8.4.1 的两条直线说明 1:1 帧的时间几乎全花在搬字节上，"减少搬运量"最诱人的一招就是把回读那一段的拷贝整个删掉：让合成着色器直接写进一块 CPU 可见的堆，宿主直接 `Map` 读，于是 `vram → READBACK` 那 33 MB `CopyBufferRegion` 不再需要。这就是方案 C 里 C-1 的分支，看着是纯赚。

用一个一次性探针（`writeback_uav_probe.cpp`，判断完即弃、不入库）在 960M 上验了它：4K RGBA8 = 33 177 600 B，三条堆各试一遍（`CUSTOM` / `CPU_WRITE_BACK` / `MEMORY_POOL_L0` 是文档推荐的组合，`READBACK` 与 `DEFAULT` 作对照），同一份着色器分别走"UAV 原地写"与"UAV 写 VRAM + `CopyBufferRegion` 到 READBACK"，每个计时点 20 次取均值、每次含 fence 等待：

| 路径 | dispatch + fence | CPU 读 33 MB |
|---|---|---|
| 自定义写回堆，UAV 原地写 | **12.05 ms** | 17.82 ms |
| VRAM + `CopyBufferRegion` | **6.43 ms** | 17.79 ms |

两条路径的 checksum 完全相同（`35554598265600000`），说明写回这条路**功能上是通的**：堆建得出来、`Map` 拿得到持续映射、着色器写进去的字节与拷贝路径一字不差。但**慢 5.62 ms**。原因是直写把一次连贯的 33 MB DMA 传输换成了 8.3 M 次跨 PCIe 的散写，每次都没有批量合并的机会（12.05 ms ÷ 33.18 MB ≈ 2.75 GB/s，正是 §8.4.1 回读那栏的费率）；`CopyBufferRegion` 快在它走的是拷贝引擎的连续传输，6.43 ms 折算 ≈5.2 GB/s，远高于散写能达到的带宽。CPU 读那一段两条路径一样（17.8 ms，读的是同一块 host 内存的 33 MB），也没有可省。

**结论：不落地，并把"省掉回读那次拷贝"这条路整体关掉。** 省回读只剩 §8.4.1 末段那两条：交付走共享区由宿主在 GPU 侧消费，或只回读真正变化的区域；两者都要改契约与宿主，而不是换个堆就能白拿。这个判定要随机器复核，但机理（跨 PCIe 散写 vs 拷贝引擎连续传输）不是某块卡的偶然——只有 PCIe 带宽接近显存带宽时（核显那种统一内存）才可能反过来，独显上不必重试。

### 8.5 交互体验：渐进、取消与预取

- 宿主在平移/缩放手势期间先发 `quality = DRAFT` 的 `READ_VIEW`（低层或轻量采样），手势稳定后再发 `NORMAL/HIGH` 细化；插件在同一 `view_id` 或新代次下复用已解码瓦片
- **两段式的插件侧约定（N-7 已落地）**：`DRAFT` 允许比 §8.1 的比例规则**再粗一层**，但只在放大倍数 ≤ 2 时这么做（`scale / level_footprint <= 2`），超过就退回比例规则——再粗下去画面不可读，省下的时间换不回来。这样 J2K 的 resolution 层、JPEG XL 的 DC 层、AVIF/HEIF 的 `thmb` 层在“中等缩小”时也能用上，而不是只在缩到很深处才生效。第二段由宿主导：手势停下后用**新的 `view_id`** 发 `NORMAL`，插件按 §8.1 的规则取覆盖视口的最细层；`DRAFT` 的瓦片若被新的代次淘汰，已解码内容仍留在瓦片缓存里可复用。
- `APPROXIMATE` 只在真的做了妥协时置位：`DRAFT` 且（选了比比例规则更粗的层 / 结果被上采样 / 缩小视图用了 NEAREST）。`DRAFT` 若正好落在与 `NORMAL` 同一层且 1:1，结果本来就已经是最终答案，不置 `APPROXIMATE`，避免宿主为同一帧再发一次请求。
- 新视口可先由已缓存层返回即时画面，高分辨率层在后台解码完成后由下一次请求细化；插件内部按 `view_id` 丢弃过期排队工作，但保留已解码瓦片
- `cancel(instance, request_id)` 取消当前调用；`view_id` 递增用于丢弃过期预取与合并重复请求
- 预取由视口驱动：优先方向上的相邻瓦片、下一更高分辨率层的视口覆盖块、以及 LOD 混合所需的相邻层；队列总字节/显存上限为缓存预算的 1/4
- `READ_VIEW` 在 `invoke` 线程只做编排与等待，不执行重 CPU 解码；CPU 解码在线程池，GPU 解码/合成/回读在 GPU 队列与拷贝队列

### 8.6 无金字塔与降级策略

- `DRAFT`：无金字塔时允许稀疏采样有界数量瓦片（快速概览/手势），采样核可退化为 NEAREST/BILINEAR；最多读取的瓦片数由插件按预算限制，并在元数据置 `DRAFT`
- `NORMAL` / `HIGH`：优先使用原生金字塔；无金字塔时仅在覆盖瓦片数 × 估算内存在预算内时全量覆盖解码，否则返回 `IVP_STATUS_UNSUPPORTED` / `OUT_OF_MEMORY` 并提示需生成金字塔（自动生成作为后续阶段能力）
- 单块格式（baseline JPEG/PNG/单条带 TIFF）按 6.3 处理；禁止为视口浏览隐式整幅解码
- 硬件解码不可用或单块失败时自动回退 CPU，元数据置 `HW_FALLBACK`，结果仍应满足正确性验收

## 9. 缓存与内存预算

- 缓存分层：
  - 索引缓存：偏移表，常驻，按句柄计
  - GPU 纹理缓存：键 `(level, tx, ty, texture_format)`，值包含硬件解码 surface/纹理与元数据；按显存字节计 LRU
  - CPU 瓦片/回读缓存：键 `(level, tx, ty, output_format)`，用于 `READ_TILE`、无 GPU 路径或回读结果复用；按 CPU 内存字节计 LRU
  - staging/回读池与共享输出槽位：按帧复用，不进入 LRU 内容缓存
- 策略：GPU 与 CPU 分别使用 LRU、分别计预算；默认 CPU 缓存 512 MB，GPU 显存预算由插件按适配器可用显存与宿主上限取较小值（默认建议不超过可用显存的 25% 且 ≤ 2 GB，可配置）；单瓦片超过对应预算 1/8 时不入缓存
- 预算来源：宿主通过 `OPEN` 的 `IvpLoadOpenRequest` 下发初始预算，运行期用 `IVP_LOAD_SET_BUDGET` 调整（宿主内存压力变化时不重开文件）；低于插件下限（CPU 32 MB）时抬高并以 `INFO` 回报真实值，不报错。未下发预算的宿主（契约 v2 及更早）仍用默认值
- 当前视口覆盖瓦片在帧完成前固定（pin），不被 LRU 淘汰；正在解码/回读的 resource 不计为可淘汰
- 不计入内容缓存但计入峰值的部分：文件映射（页缓存管理）、解码器 CPU 临时缓冲（按「CPU 预算 × 1.5」估算）、硬件解码 surface pool、staging 缓冲、GPU 命令/描述符开销；`INFO` 对外声明 CPU/GPU 峰值估算
- `INFO` 回报：CPU/GPU 命中率、命中/未命中计数、当前占用、硬件回退计数、最近一次解码与视口耗时、后端状态
- 一致性：图源按只读打开，不做文件变更失效；文件被外部改写属于未定义行为

## 10. 线程模型、预取与取消

- 插件实例内持 CPU 解码线程池，线程数 `clamp(hardware_concurrency() - 1, 1, 8)`；GPU 解码、采样合成与回读由独立 GPU/拷贝队列推进
- `READ_TILE` 一次只解一块；`READ_VIEW` 编排多块解码与一次合成；`PREFETCH` 可一次投递多块/多层提示
- `PREFETCH` 搭载 `(level, tx, ty)` 列表 + 视口方向提示；队列按「离当前视口近的优先」；显式预取与视口推断预取合并去重
- 取消：`cancel(instance, request_id)` 置标志；CPU 解码在瓦片边界检查，GPU 工作通过 fence/队列优先级丢弃未开始项；已入缓存的结果不丢弃
- 主线程（`invoke` 所在线程）不做重活：缓存命中直接返回，未命中则编排工作项并等待本次视口所需工作完成；视口采样本身按目标行带切分投到同一个池，行带互不重叠（每带只写自己那段输出、只清自己未采样的行），因此像素与线程数无关；预取与过期视口工作在后台继续或取消
- GPU 设备丢失/驱动错误：取消队列中的 GPU 工作，标记当前实例硬件后端不可用；当前请求在超时预算内尝试 CPU 回退，否则返回 `IVP_STATUS_BACKEND_ERROR` 并附带回退建议
- 多实例之间不共享 GPU 设备/缓存；进程退出或实例销毁时统一回收

## 11. 错误、降级与诊断

| 情形 | 状态码 | 附加信息 |
| --- | --- | --- |
| 路径不存在 / 无读权限 | `IVP_STATUS_IO_ERROR` | 路径 + errno/GetLastError |
| 容器不识别 | `IVP_STATUS_UNSUPPORTED` | 已识别的 magic 列表尾部 |
| 坐标/层/视口越界或非有限值 | `IVP_STATUS_INVALID_ARGUMENT` | 合法范围 |
| 单块或视口输出超过预算/载荷上限 | `IVP_STATUS_OUT_OF_MEMORY` | 需要字节数 vs 可用预算 |
| 硬件后端不可用 / profile 不支持 | `IVP_STATUS_OK` + 元数据 `HW_FALLBACK`（自动回退）；无可用后端时 `IVP_STATUS_UNSUPPORTED` | codec/profile/驱动诊断 |
| GPU 设备丢失且回退失败 | `IVP_STATUS_BACKEND_ERROR` | 设备/驱动错误串 + 是否已禁用硬件 |
| 瓦片损坏 | `IVP_STATUS_PLUGIN_ERROR` | 瓦片坐标 + 解码器错误串；`ALLOW_PARTIAL` 时改为局部缺失 + `PARTIAL` |
| 无金字塔/无随机访问且质量档不允许降级 | `IVP_STATUS_UNSUPPORTED` / `OUT_OF_MEMORY`，元数据置 `NEEDS_PRETILE` | 覆盖瓦片数/预算 + 需预处理的格式与尺寸 |
| 宿主取消 | `IVP_STATUS_CANCELLED` | — |
| 未实现的可选 op / 旧契约版本 | `IVP_STATUS_UNSUPPORTED` | 建议的最低契约版本 |

原则：错误必须可定位到「哪个句柄、哪层、哪块、哪个 view_id」；`error_text` 长度受 `IVP_MAX_ERROR_TEXT`（256 B）限制，超长信息截断但保留坐标前缀。损坏单块不升级为失败整个视口：默认返回局部空白并继续，元数据置 `PARTIAL`。

## 12. 安全与不可信输入

- 所有偏移/长度先与文件大小、映射长度比较；`offset + size` 用 64 位无符号运算并检查溢出
- 网格上限：`tiles_x * tiles_y <= 2^31`，单层像素数 `<= 2^40`（超出即声明不支持）
- 声明解压后字节数（BigTIFF 的 uncompressed size 标签）必须与 `tile_width * tile_height * channels * bytes_per_channel` 一致或更小，否则拒绝
- 硬件解码器视为不可信输入处理路径：运行在沙箱进程内，所有 surface 尺寸、对齐、格式与数量在创建前校验；限制同时存在的解码 surface、staging 与输出缓冲数量，禁止无上限重试/重排
- 解码器分配上限与缓存预算分开统计，避免单块撑爆；CPU/GPU 预算耗尽时先淘汰缓存，仍不足则拒绝请求
- 视口请求校验：`src_width/src_height > 0`、`dst_width/dst_height > 0`、坐标有限、旋转仅 0/90/180/270、输出字节数不超过缓冲容量与共享槽位范围；共享区写入前校验偏移/长度
- 设备丢失、解码超时、驱动错误按第 10/11 节降级与诊断，不拖垮宿主；插件不写盘（暂不持久化金字塔），不给宿主文件句柄

## 13. 格式支持与解码方案

### 13.1 统一适配模型

每个格式由 `FormatAdapter` 负责探测、索引与压缩数据定位，`DecodeBackend` 负责把一块压缩数据解成像素。适配器默认只做「按块/按层按需解码」，禁止先解整幅再切片；只有 13.6 明确允许的预算内预处理例外。

```c
enum
{
    IVP_LOAD_CODEC_UNKNOWN = 0,
    IVP_LOAD_CODEC_TIFF_NONE = 1,
    IVP_LOAD_CODEC_TIFF_LZW = 2,
    IVP_LOAD_CODEC_TIFF_DEFLATE = 3,
    IVP_LOAD_CODEC_TIFF_PACKBITS = 4,
    IVP_LOAD_CODEC_JPEG = 10,
    IVP_LOAD_CODEC_JPEG2000 = 11,
    IVP_LOAD_CODEC_HTJ2K = 12,
    IVP_LOAD_CODEC_JPEG_XL = 13,
    IVP_LOAD_CODEC_AV1 = 14,
    IVP_LOAD_CODEC_HEVC = 15,
    IVP_LOAD_CODEC_PNG = 16,
    IVP_LOAD_CODEC_WEBP = 17    /* SDK 保留；插件不实现 */
};
```

`IvpLoadLevelDesc.compression` 使用上述 codec id，`codec_profile` 区分 JPEG baseline/progressive、J2K Part 1、HTJ2K Part 15、VarDCT/Modular、AV1/HEVC 等；grid 行列数、cell 尺寸、DWT 分辨率层数等格式特有参数通过 `struct_size` 追加字段，不在通用结构里放指针。

各格式的随机访问能力决定大图策略：

| 格式 | 随机访问单位 | 低分辨率能力 | 大图主路径 |
| --- | --- | --- | --- |
| BigTIFF tiled | tile（`TileOffsets`/`TileByteCounts`） | SubIFD/多 IFD 原生金字塔 | 直接按 tile/层解码 |
| TIFF stripped | 行带，无独立 tile | 无（插件自建 1/2、1/4、1/8） | 按行带解码 + 内存金字塔（13.2.1） |
| JPEG 2000 / HTJ2K | codestream tile | DWT 分辨率层（2^n） | tile + resolution factor 局部解码 |
| JPEG XL | preview/DC/渐进；group 非公共 API | preview/DC/progressive | 预算内整帧缓存；否则预瓦片或 v0.5 group-selective |
| AVIF/HEIF grid | grid cell（独立 AV1/HEVC 帧） | `thmb` 缩略项（预览层） | 按 cell 解码，视口只覆盖所需 cell；缩小视口改用缩略层 |
| AVIF/HEIF 单帧 | 无（整帧） | `thmb` 缩略项（预览层） | 预算内整帧缓存；否则预瓦片 |
| DICOM WSI | 帧（Supplement 145 tile） | 无（同一切片各层的文件由宿主各自实例化） | 按帧解码，`TILED_FULL`/`TILED_SPARSE` 映射瓦片（13.2.3） |
| JPEG/PNG | 无（整帧） | 无 | 6.3 受限降级 |

### 13.2 BigTIFF 解码方案

**索引与校验**

- 解析 BigTIFF 头：字节序、版本 43、offset size 8、首个 IFD 偏移；所有 IFD entry 的 count/value offset 按 64 位读取，文件偏移相对文件起点，`offset + size` 用无符号 64 位检查溢出。
- 扫描 IFD 链与 SubIFD（tag 330）形成层表；检测循环引用与最大深度，拒绝 `tiles_x * tiles_y` 与 `TileOffsets`/`TileByteCounts` 数量不一致的层。
- 读取关键标签：`ImageWidth`/`ImageLength`、`BitsPerSample`、`Compression`、`PhotometricInterpretation`、`SamplesPerPixel`、`PlanarConfiguration`、`TileWidth`/`TileLength`、`TileOffsets`/`TileByteCounts`、`Predictor`、`ExtraSamples`、`SampleFormat`、`JPEGTables`，以及 SVS/Aperio 的层描述标签。
- `OPEN` 阶段只建层表和按需索引；首次访问某层时顺序扫描该层 `TileOffsets` 并缓存，不一次性载入全部瓦片表。

**压缩分发**

| `Compression` | 解码路径 | 说明 |
| --- | --- | --- |
| 1（未压缩） | 直接视图/上传 | 校验 `uncompressed size` 与 tile 尺寸匹配 |
| 5（LZW）/ 32773（PackBits） | 自研解压（`decoder_tiff_codecs.cpp`） | CPU；Predictor 在其后应用 |
| 8 / 32946（Deflate） | zlib（系统库优先，否则编 `third_party/zlib` 子模块） | CPU；有界解压到 tile 缓冲，`IMAGELOADER_HAVE_ZLIB` 关时该块报不支持 |
| 6（旧 JPEG，弃用） | libjpeg-turbo 或按需支持 | 仅兼容旧文件 |
| 7（JPEG，new-style） | 基线：D3D12 Video（失败回退 libjpeg-turbo）；progressive：libjpeg-turbo | 使用 `JPEGTables` 拼接表，按 `TileWidth/TileLength` 校验输出 |
| 33003 / 33005 / 33004 / 34712（JPEG 2000） | 见 13.3 | 每个 TIFF tile 是一份完整 JP2/JPH（或裸码流），`LocateJpeg2000Payload` 按 box 长度定位 `jp2c`，再由 SIZ Rsiz 选 OpenJPEG 或 OpenJPH；`33003`（Aperio sYCC）在压缩标签与 `PhotometricInterpretation = 6` 同时成立时按 sYCC 逆变换，只写 33003 而声明 RGB 的文件仍按 RGB 解 |

**像素规整**

- 支持 `Predictor` 2（水平差分）与浮点 Predictor 3；Predictor 在 CPU 解码路径应用，硬件 JPEG 路径不重复应用。
- `PlanarConfiguration` 1（chunky）与 2（planar）统一到请求的输出格式；通道数/位深/有无符号/浮点按 `BitsPerSample` + `SampleFormat` 校验。
- `PhotometricInterpretation` 支持 MinIsBlack、MinIsWhite、RGB、Palette、YCbCr（含 subsampling 与 JPEG tables）、CFA 暂不支持并明确诊断。
- `ExtraSamples` 关联 alpha/非预乘 alpha；`ICC profile` 与目标色彩空间在 CPU/GPU 颜色转换阶段处理，避免各解码器各自实现一套。
- 边缘 tile 按真实宽高输出，不补黑边；压缩数据解码尺寸大于声明 tile 或超出预算时拒绝该块。

**分期**：v0.1 打通 tiled BigTIFF + 未压缩/基础 JPEG CPU 路径；v0.2 接入 JPEG 硬件路径与 Deflate/LZW/PackBits；v0.3 接入 J2K/HTJ2K 与 SVS/OME-TIFF/DICOM WSI 的 SubIFD/多帧索引。

#### 13.2.1 stripped TIFF 的内存金字塔

stripped TIFF 的行带是文件里唯一可寻址单位，因此缩小视图过去只能整幅读 level 0。`format_tiff.cpp` 现在在解析完成后为这类文件补一层内存金字塔（P2-3）：

- **触发条件**：只有一个可读 IFD（没有 SubIFD/多 IFD 链）、不是 tiled、`PlanarConfiguration = 1`、层 0 的 `tiles_x = 1`、像素格式在本节支持范围内，且单条行带的解码字节数不超过 64 MiB（`kSyntheticStripBudget`）。tiled 文件本身已有小块随机访问，planar 文件要按平面重组，都不生成。
- **层级**：按 2 的幂追加 1/2、1/4、1/8，最多 3 级（`kSyntheticMaxShift`），且当某一级任一边小于 256 像素（`kSyntheticMinDimension`）时停止，避免为小图堆出无用的稀疏层。
- **几何**：合成层的 `tile_width` 取整幅宽、`tile_height` 取 `行带高 >> shift`，即一级的一行带正好对应源级 `2^shift` 条行带；宽高按向上取整换算，行带号与源行带对齐，不做二次分摊。
- **解码**：`DecodeSyntheticTile` 按输出行带定位源行带区间，逐条调用源级的 `DecodeTile`（走同一条 JPEG/J2K/未压缩 + 调色板/光度转换路径），做 `2^shift × 2^shift` 盒式均值后写回目标格式；右/下边缘按实际覆盖范围缩小除数，不补黑边、不复制边缘像素。峰值内存是「一条源行带 + 一个输出行带 + 一列累加器」，与层数无关。
- **契约语义**：合成层不写 `IVP_LOAD_LEVEL_NATIVE_PYRAMID`，也不置 `IVP_LOAD_SOURCE_NATIVE_PYRAMID`——它们不是文件里的层；`EnsureTileIndex` 对合成层直接返回成功，`GetTileLocation` 明确报「synthetic TIFF level has no file location」。宿主看到 `level_count > 1` 仍可按 8.2 选层，`READ_VIEW` 因此能落到 1/2、1/4、1/8 层。
- **限制**：行带过大（单条超预算）或整幅只有一条行带的文件不会生成金字塔，仍走 13.6 的降级/`NEEDS_PRETILE`；合成层每次 `READ_VIEW` 都要回源解码对应行带，命中依赖 tile cache，不做持久化（与 13.1「首版不持久化自建金字塔」一致）。

#### 13.2.2 SVS / OME-TIFF 的页与层语义

多页 TIFF 有两种目录来源，语义不同：IFD 链上的每个目录是**一页**（SVS 的基线、缩小图、label、macro 都是页），SubIFD（tag 330）是**同一页的缩小层**。`ParseIfd` 现在分别计数（`page_count_` 与 `TiffLevel::from_sub_ifd`），页数大于 1 时置 `IVP_LOAD_SOURCE_MULTI_PAGE`；层表仍按像素数降序，SubIFD 层继续标 `IVP_LOAD_LEVEL_NATIVE_PYRAMID`。

`ClassifyPages` 在有 WSI 标记时过滤页：

- **判定**：任一层 `ImageDescription`（tag 270，≤1 MiB 有界读取）含 `Aperio` 或 `|AppMag` 即视为 Aperio SVS；含 `<OME ` 或 `<OME>` 即视为 OME-TIFF。两者都没有的普通多页 TIFF（文档扫描）**不过滤**，每页仍是一层。
- **SVS**：`ImageDescription` 以 `label`、`macro`、`thumbnail` 开头的页是载玻片标签与宏观照，不是金字塔层，直接移出层表——否则缩小到极端比例时宿主会挑中 387 px 的标签图当“最粗层”，画面变成条码标签。面积最大的页无论描述如何都保留，避免把整幅基线误删。
- **OME-TIFF**：OME 每写一个 plane 就写一个 IFD，所以一个 planed RGB 层会以相同几何重复 3 次。同一 `(width, height)` 只保留第一页，其余移出层表；通道合并需要契约提供通道概念，本版只出首通道。
- 过滤只影响 `PROBE`/`OPEN` 报出的层表，`DecodeTile` 仍按保留层的 `TileOffsets`/`StripOffsets` 原样取块。

**未做**（需要契约或更多格式工作）：Aperio `MPP`/`AppMag` 与 OME `PhysicalSizeX` 的物理尺度（`IvpLoadSourceDesc` 无对应字段，要先改 SDK）、真正的通道合并、`TiffData` 把 IFD 严格映射到 `<Image>`/`<Channel>`、DICOM WSI 分片（见 §13.2.3）。

#### 13.2.3 DICOM WSI 的分片

DICOM WSI（Supplement 145）把一张切片切成二维帧网格，每个文件是金字塔的一层，帧就是瓦片。`src/format_dicom.*` 只做“一文件一层”：契约 `OPEN` 吃单条路径，把多层文件聚合成一座金字塔不在适配器职责内，宿主按层各开一个实例（与 SVS 的多文件金字塔一致）。容器 id 报 `IVP_LOAD_CONTAINER_UNKNOWN`——契约没有 DICOM 常量，这与裸 HEVC 流是同一先例，不为一个容器改 SDK 版本。

**识别与元数据**：128 字节 preamble + 魔数 `DICM`，在 offset 128；`Source::Open` 的头部探针因此从 16 字节扩到 132 字节。随后按显式 VR（长 VR 表 `OB`/`OD`/`OF`/`OL`/`OV`/`OW`/`SQ`/`UC`/`UN`/`UR`/`UT` 走 12 字节头）或隐式 VR 读文件元组，取 `(0002,0010)` 传输语法后再进数据集。所有长度在分配前做文件边界校验，序列深度、元素数、帧数、单帧字节数都有上限（`kMaxSequenceDepth = 4`、`kMaxElements/kMaxFrames = 1<<18`、`kMaxFrameBytes = 512 MiB`），未定义长度 item 直接拒绝。

**传输语法**：只放开隐式 LE `1.2.840.10008.1.2`、显式 LE `.1.2.1`、JPEG baseline `.4.50`、JPEG 2000 `.4.90/.4.91`、HTJ2K `.4.201/.4.202/.4.203`；Big Endian `.1.2.2`、Deflated `.1.2.1.99`、RLE `.1.2.5`、JPEG lossless/extended `.4.51/.4.57/.4.70`、JPEG-LS `.4.80/.4.81`、多分量 `.4.92` 一律带 UID 明确拒绝，不做“猜一个试试”。

**帧→瓦片**：`(0048,0006)/(0048,0007)` 给整幅 `TotalPixelMatrixColumns/Rows`，`Rows/Columns` 给单帧尺寸，`(0028,0008)` 给帧数。`TILED_FULL` 的帧按行主序铺满网格，帧数必须是网格的整数倍（多焦距平面按整个网格重复，契约没有平面选择器，取第一平面）。`TILED_SPARSE` 走 `(5200,9230)` → `(0048,021A)` → `(0048,021E)/(0048,021F)` 的共享/逐帧位置反查 tile 坐标，帧数可以少于网格（未扫描的瓦片是空洞，`size == 0`，`DecodeTile` 输出全 0），首次写入优先。

**像素**：

- 未压缩帧按 `Rows/Columns/SamplesPerPixel/BitsAllocated` 直接切片（每帧定长、帧内行主序），8 位样本 `×257` 展宽到 16 位通道空间，16 位样本左对齐透传（不按 `BitsStored` 右移，`bits_stored_` 只做校验）；`PlanarConfiguration` 只接受 0。
- 光度解释：`MONOCHROME2`/`RGB` 直读；`YBR_FULL`（4:4:4，每像素 `Y Cb Cr` 三样本）与 `YBR_FULL_422`（4:2:2，每两个水平相邻像素共享一组色度，按 `Y1 Y2 Cb Cr` 存，即 2 样本/像素）在 `DecodeNativeFrame` 里按全范围 BT.601 转成 RGB，系数 `1.402 / 0.344 / 0.714 / 1.772` 以千分整数定点实现、逐通道 clamp；`ReadSample` 已把 8 位样本 `×257` 展宽，所以色度中心取 `128×257`（8 位）或 `32768`（16 位），两种位深共用一套算式。`YBR_FULL_422` 的色度对跨两列，行尾没有半对，因此未压缩时要求 `Columns` 为偶数，奇数直接报不支持。`YBR_RCT`/`YBR_ICT` 描述码流自身的色彩变换（JPEG 2000 后端已经应用），只在封装帧接受，未压缩时报不支持；`YBR_FULL*` 要求 `SamplesPerPixel == 3`。
- 封装帧（未定义长度 `(7FE0,0010)` + Basic Offset Table + 每帧一个 fragment）复用 `DecodeBlockRequest` 接缝：先 `LocateJpeg2000Payload` 剥掉 `jp2h`/`ftyp` 盒并校验码流宽高等于 `Columns/Rows`，再按 `SIZ Rsiz` 在 JPEG 2000/HTJ2K 后端之间路由，`CanDecodePixels` 预检，后端缺失时 `OPEN` 就报 `UNSUPPORTED`。**关键差异**：一帧是整幅图（自身可能内含多 tile），必须传 `tile_index = kWholeImageTile` 让 OpenJPEG 走 `opj_decode`；写 `0` 会走 `opj_get_decoded_tile` 只解出左上角一块（`j2k_ht.jph` 是 12 个内部 tile，最初就是这样只解出 64×64）。边缘帧按真实宽高 `memcpy` 裁剪到输出缓冲。
- 输出格式：8 位源 → `IVP_FORMAT_RGBA8`，16 位源 → `IVP_FORMAT_RGBA16`；灰度复制到三个通道，YCbCr 一律转 RGB 后输出（宿主与所有后端都只认 RGB）。

**边界**：`SourceFlags()` 返 0（单文件不冒充原生金字塔，也不置 `MULTI_PAGE`/`GRID`），`PlaneCount() == 1`，`IsSingleBlock()` 为 false，`EnsureTileIndex` 恒真（索引在 `Parse` 建好，解码期无锁、可并发）。测试 `imageloader_dicom_test` 自建 Part 10 文件覆盖 `TILED_FULL` 未压缩（含逐像素比对与越界拒绝）、`TILED_SPARSE` 缺帧补黑、`YBR_FULL` 4:4:4 与 `YBR_FULL_422` 4:2:2（逐像素与浮点 BT.601 期望值比对 ±2，含“两个像素共享同一色度”、“色度对不跨行”的断言）、HTJ2K 逐像素对 `j2k_ht_rgb8.raw`、JP2 几何，以及九类拒绝（BE、`YBR_FULL_422` 奇数 `Columns`、未压缩 `YBR_RCT`、`YBR_FULL` 配 `SamplesPerPixel 1`、`MONOCHROME1`、`BitsAllocated = 32`、fragment 少于帧数、网格超上限、无 `DICM`）。**未做**：多文件层聚合、`(0028,0030) PixelSpacing`/`(0048,0001/0002)` 物理尺度（需先给 SDK 加字段）、通道合并、JPEG-LS/JPEG lossless 封装、Deflated 传输语法（`.1.2.1.99`，那是整数据集 deflate，与 TIFF Deflate 无关）。

### 13.3 JPEG 2000 解码方案

**容器与码流**

- 支持裸 codestream（`.j2k`/`.jph`）、JP2（`.jp2`）和 JPH 容器。JP2 解析 `ftyp`、`jp2h`（`ihdr`、`colr`、`pclr`、`cmap`、`cdef`、`res `）与 `jp2c`；JPH 同样按 box 定位 codestream。
- codestream 解析 `SOC`、`SIZ`、`COD`、`COC`、`QCD`、`SOT`、`SOD`、`EOC`：从 `SIZ` 取参考网格与 tile 尺寸、分量数、位深、子采样；从 `COD`/`COC` 取分解层数（DWT resolution levels）、code-block 与 progression。
- 建立 tile-part 索引（SOT 偏移与 `Psot`），支持一个 tile 跨多个 tile-part；不依赖 `TLM` 也能按顺序扫描定位，`TLM` 仅作加速。

**局部解码**

- CPU 主路径：Part 1 用 OpenJPEG，Part 15 HTJ2K 用 OpenJPH；两者共用 `DecodeBackend` 输出规整层。
- 用参考坐标的 decode area（`opj_set_decode_area`）与 `opj_set_decoded_resolution_factor` 按视口/选层解码；禁止先 `opj_decode` 整幅再裁剪。分辨率因子选 `2^n` 层，再配合视口采样做非 2 次幂缩放。已落地为 `FormatAdapter::DecodeRegion` + `DecodeBlockRequest::area_*`（绝对参考网格坐标，`area_width/height = 0` 表示整块），后端不支持时适配器本地裁剪兜底。
- 只解码覆盖视口的 tile（Part 1）；HTJ2K（Part 15）受 OpenJPH 能力所限无法选 tile，改为“整层解码 + 裁剪 + 预算封顶”，超预算映射 `NEEDS_PRETILE`（见 §7.3.4）。DWT 分辨率层是低分辨率近似，用于 `READ_VIEW` 选层，不把低分辨率层当成精确 ROI。**最粗的几层在 tile 缩小到不足 1 个样本时同样无法单 tile 解码**（OpenJPEG 会拒绝），适配器对这类层改走“整层解码 + 裁剪 + 同层缓存”（`kWholeImageTile`），与 HTJ2K 共用一条路径。
- 应用 MCT/ICT/RCT（后端反变换）、`colr`（enumCS 16/17/18 → sRGB/灰度/sYCC；method 2 的 ICC 无色彩管理模块，保持“未声明”）、`cdef`（Typ 1 alpha 生效，Typ 2 premultiplied 拒绝）、`pclr`/`cmap`（单分量索引 → 调色板展开，映射跨多分量时保持原样本）；多分量超限或未知 Part 2 扩展返回明确的不支持诊断。
- 硬件：Windows 没有通用固定功能 J2K 解码器，首版全部 CPU（每 tile 可并行）；后续可评估 nvImageCodec/nvjpeg2k 等 GPU Compute 后端，但必须有逐块 CPU 回退，不进入 v0.3 验收依赖。

**分期**：v0.3 支持独立 JP2/J2K/JPH 及 BigTIFF/SVS/DICOM WSI 内嵌 J2K/HTJ2K；GPU Compute 留待 v0.4 评估。

**落地状态（第一步：容器与 DWT 分级探测）**

- `src/format_jpeg2000.*` 已实现 JP2 box 定位（`ftyp` brand 判 `jph `、`jp2c` 偏移/长度；`ftyp` 之外的 box 只按长度跳过）与裸 codestream 识别，`SIZ`/`COD` 取值（参考网格、tile 尺寸、分量数与位深/子采样、分解级数、progression、5/3 与 9/7）以及 SOT tile-part 索引（`Psot`，`Psot = 0` 时向前扫 `FF90`/`FFD9`，靠 packet header 的 bit-stuffing 保证不误命中）。
- `PROBE`/`OPEN` 只读 marker 头：每个 tile-part 只读 12 字节 SOT，码流多大都是 O(tile-part 数)，从不触碰 packet 数据与像素。
- DWT 分辨率层直接映射成契约层：第 r 层的尺寸是参考网格按 `2^r` 上取整后的差，tile 尺寸同比缩小（钳到层尺寸），tile 数不变，`footprint = 2^r`，层标志置 `IVP_LOAD_LEVEL_RESOLUTION_LEVELS`，`SourceFlags` 置 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`（最低几层就是可用的低分辨率图）。单一 tile 的码流额外置 `SINGLE_BLOCK | NO_RANDOM_ACCESS`。
- 常量上限：分量 ≤ 4、分辨率层 ≤ 33、tile 总数 ≤ 2^20、tile-part ≤ 65536、单 tile-part ≤ 256 MiB、边长 ≤ 2^30、box 与 marker 段各有条数上限；所有偏移在 `ReadVector`/`ReadAt` 前先做文件边界校验。
- 当前**已解像素（第二步：OpenJPEG 单 tile 解码）**：`src/decode/decoder_openjpeg.*` 以 `Kind()=CPU` 注册，`format_jpeg2000` 的 `DecodeTile` 拼出“主头 + 该 tile 的 tile-part + `EOC`”的迷你码流，交给 `opj_get_decoded_tile`（不是 `opj_decode`，后者按整幅 grid 返回）并按层设 `opj_set_decoded_resolution_factor`；分量 1/2/3/4 映射灰度/灰度+alpha/RGB/RGBA，MCT 由 OpenJPEG 反变换，子采样按比例最近邻上采样，位深归一化到 16 位后写 `RGBA8`/`RGBA16`。细节与构建踩坑见 §7.3.3。
- **第五步：色彩、调色板与视口裁剪**：`jp2h` 子 box 下钻解析 `colr`（enumCS 16/17/18）、`cdef`（Typ 1 alpha，Typ 2 拒绝）、`pclr`/`cmap`（单索引分量展开，跨分量映射不算 indexed），结果放进 `Jpeg2000Header::colour_space`/`alpha_component`/`palette*`，经 `DecodeBlockRequest` 透传给后端；`decoder_openjpeg` 在 `request.colour_space == sYCC` 时按 ITU-T T.800 附录 E 做逆矩阵（分量归一化到 [0,1]、chroma 减 0.5、子采样最近邻上采样），`alpha_component` 指定 opacity 分量，`palette` 命中时用 `Jpeg2000PaletteLookup` 展开索引。视口裁剪走 `FormatAdapter::DecodeRegion(level, tx, ty, x, y, w, h, ...)` → `opj_set_decode_area`，失败或后端不理会时由适配器裁剪整 tile 兜底。`pclr`/`cmap` 之外仍不做的：ICC（method 2）色彩管理、Part 2 的多分量映射、JP2 `res ` 重采样。
- **第四步：TIFF 内嵌 J2K/HTJ2K（33003/33004/33005/34712）**：WSI 风格 TIFF（Aperio SVS 等）每个 tile 存的是一份**完整 JP2 文件**，所以 `format_tiff` 不能把整块字节直接交给解码器。新增 `LocateJpeg2000Payload(const uint8_t*, size_t, Jpeg2000Payload&, ...)`（`src/format_jpeg2000.*`）：裸码流直接接受；boxed 载荷按每个 box 自己的长度跳过，遇到 `jp2c` 取其负载区间，长度全部对着剩余字节校验，再在有限前缀里找 `SIZ` 读 `Rsiz`（判 `HTJ2K`）与参考网格。`TiffAdapter::DecodeJpeg2000Tile` 用它定位码流后按 `codec = ht ? HTJ2K : JPEG2000` 请求 `DecodePixels`（`tile_index = 0`、`resolution_reduction = 0`，因为每个 TIFF tile 就是一条单 tile 码流），并先校验码流声明的宽高与 TIFF 声明的 tile 尺寸一致；`CanDecodePixels` 不满足时明确 `UNSUPPORTED`。**`33003`（Aperio “JPEG 2000 YCbCr”）按 sYCC 解**：压缩标签与 `PhotometricInterpretation = 6` 同时成立时给 request 打 `kDecodeColourSycc`，否则按 RGB（`tiff_j2k_ycbcr.tif` 夹具就是“标签写 33003、样本仍是 RGB”的情形，测试据此断言严格相等）。`MapTiffCompression` 补上 `33005`；`PlanarConfiguration=2` 的 J2K 明确不支持。
- **第三步：HTJ2K 像素（整层解码 + 裁剪）**：`src/decode/decoder_openjph.*`（`third_party/openjph` `0.33.0`）以 `Kind()=CPU` 注册并只声称 `IVP_LOAD_CODEC_HTJ2K`；适配器在 `DecodeTile` 里按 `(level, format)` 缓存“整层缩小图”，`resolution_reduction = level` 交给 OpenJPH 重建，再按 `(tx,ty)` 裁剪；层像素超 `max_pixels` 或码流超 512 MiB 时 `OUT_OF_MEMORY` → 会话层 `NEEDS_PRETILE`。OpenJPH 无 tile/ROI，这条路**不是**逐 tile 解码，细节与边界见 §7.3.4。
- 无 J2K 后端时（子模块缺失或 `IMAGELOADER_WITH_OPENJPEG=OFF`）`DecodeTile` 仍返回 `UNSUPPORTED`（错误文本说明本构建未编译 J2K 解码器），`READ_TILE`/`READ_VIEW` 经会话层映射成明确诊断，不返回假数据；HT 码流同理看 `IMAGELOADER_WITH_OPENJPH`。
- 测试：`tests/jpeg2000_test.cpp` 用四份夹具（`j2k_still.jp2` 256×192/tile 64/8bit 4:2:0 子采样、`j2k_raw.j2k` 裸码流、`j2k_rgb16.jp2` 128×96/tile 32/16bit 4:4:4、`j2k_ht.jph` 256×192/tile 64/8bit HTJ2K 裸码流 + `j2k_ht_rgb8.raw`）钉住几何、7 个分辨率层、tile-part 覆盖整条码流、换算后的层表、单 tile 像素解码（16 位夹具与 ffmpeg `rgb48be` 参考逐通道比对，容差 max ≤ 2；level 0/3/6 的 tile 尺寸、重复解码一致、粗层读入字节更少）、HT 整层裁剪后与源完全一致（容差 0）以及 HT 层预算拒绝，并覆盖 7 类畸形输入（`Csiz = 0`、tile 尺寸 0、超大边长、`Isot` 越界、`Psot` 越界、缺 `jp2c`、非 J2K 数据）。

### 13.4 JPEG XL 解码方案

**容器与码流**

- 支持裸 codestream 与 JPEG XL 容器：校验签名，解析 `ftyp`、`jxlc`（单段 codestream）、`jxlp`（分段，按序号拼接）及 `jxll` 级别信息；`Exif`/`xml ` 等元数据只跳过，不进入像素路径。
- 用 libjxl 解析 `BASIC_INFO`、尺寸、颜色编码、`PREVIEW_IMAGE`、`FRAME` 与渐进输出事件；渐进细节通过 `JxlDecoderSetProgressiveDetail` 控制，输出回调写入目标缓冲/缓存。
- JPEG XL 的颜色路径（XYB/ICC、传递函数）和 alpha 在解码输出规整阶段统一；额外通道/spot color 首版只保留 alpha，其余记录诊断并忽略。

**随机访问约束**

- libjxl 公共解码 API 是顺序解码，不提供通用 ROI；JPEG XL 的 preview、DC 和渐进 pass 可用于快速出图，但不能当作精确的高分辨率随机访问。
- 不假设缩放图一定是瓦片金字塔：VarDCT 的 group 边界不通过公共 API 暴露为随机读接口，Modular 也不保证同等独立性。

**策略**

1. **预算内**：首次需要时完整解码一次到插件内部 tile cache/GPU 纹理，并在预算内构建内存金字塔；后续 `READ_VIEW` 只走缓存/金字塔，禁止每帧重复整帧解码。
2. **超预算且 `DRAFT`**：有 preview/DC 时解码 preview 或 DC/低渐进层作为近似预览，元数据置 `APPROXIMATE`；没有 preview 时按 13.6 返回需要预处理的诊断，不静默解整幅。
3. **超预算且 `NORMAL/HIGH`**：v0.4 只接受宿主提供的预瓦片输入；未提供时返回 `NEEDS_PRETILE` 诊断（状态用 `IVP_STATUS_UNSUPPORTED`/`OUT_OF_MEMORY`，错误文本带预算与覆盖范围）。插件自己不写盘。
4. **v0.5 评估**：基于 group 索引与 LF/DC 依赖做 VarDCT group-selective 解码（带滤波边界 overlap），先与参考解码逐像素比对；Modular 回退为整帧/预瓦片。该路径未验证前不作为 v0.4 承诺。

**分期**：v0.4 接入 libjxl 整帧/预览、预算内金字塔与 `APPROXIMATE` 路径；v0.5 评估 group-selective 与预瓦片持久化。

**落地状态（第一步：容器与 SizeHeader 探测）**

- `src/format_jpegxl.*` 已实现容器与头部探测，`PROBE`/`OPEN` 不解任何 group：
  - 识别裸 codestream（`FF 0A`）与容器（12 字节签名 box `JXL ` + `0D 0A 87 0A`）；
  - box 遍历按每个 box 自己的长度推进（`size32 == 1` 读 64 位 XLBox、`size32 == 0` 表示到文件尾），长度一律先对文件剩余字节校验，box 数受 4096 上限约束；
  - `jxll` 读级别（只接受 5/10，其余明确 `UNSUPPORTED`）；`jxlc` 取单段 codestream；`jxlp` 按序号（`index & 0x7FFFFFFF`，最高位是“最后一段”标记）排序拼成 codestream，要求序号从 0 连续且恰好一位标记为最后，`jxlc` 与 `jxlp` 混用直接拒绝；
  - SizeHeader 按 18181-1 位序解析：位流是**字节内 LSB 优先**（先读到的位是值的最低位），`small` 形式存“尺寸/8 减一”（`(u(5)+1)*8`），一般形式是 2 位选择器 + 9/13/18/30 位的偏置值（`u(n)+1`）；`ratio != 0` 时宽度按 18181-1 的固定比例表与 floor 规则导出（1:1、12:10、4:3、3:2、16:9、5:4、2:1）。
- 适配器把 JPEG XL 建模为“单块、无随机访问”：两层（`0` 全分辨率、`1` DC 的 1/8），`LevelInfo.flags` 置 `IVP_LOAD_LEVEL_NO_RANDOM_ACCESS`（有 DC 层时再加 `IVP_LOAD_LEVEL_RESOLUTION_LEVELS`）、`SourceFlags` 置 `SINGLE_BLOCK | NO_RANDOM_ACCESS`，`Container()` 报 `IVP_LOAD_CONTAINER_JPEGXL`。`DecodeTile` 把 `jxlp` 的各段拼成一份码流后交给 `IDecodeBackend`（codec 为 `IVP_LOAD_CODEC_JPEG_XL`），像素预算或码流预算不足时返回 `OUT_OF_MEMORY`（会话层映射 `NEEDS_PRETILE`）；没有 libjxl 后端时明确 `UNSUPPORTED`，不返回假数据。
**落地状态（第二步：libjxl 整帧像素解码，v0.4）**

- `src/decode/decoder_libjxl.*` 认领 `IVP_LOAD_CODEC_JPEG_XL`，`Kind()=CPU`（JPEG XL 在 D3D12 上没有 decoder profile，这条路径不存在硬件回退，失败即坏码流）；`JpegXlSoftwareDecoderAvailable()` 反映 libjxl 是否编进本构建，`IMAGELOADER_WITH_LIBJXL=OFF` 或子模块缺失时工厂返回空、`DecodeTile` 仍是明确的 `UNSUPPORTED`。
- 解码一次一条码流、只出一帧：`JxlDecoderSubscribeEvents(BASIC_INFO | FULL_IMAGE)`、`JxlDecoderSetInput` + `JxlDecoderCloseInput`（输入已完整，`NEED_MORE_INPUT` 视为码流被截断）、`JxlThreadParallelRunner` 用默认工作线程数（WSI 单线程慢一个量级）。`have_animation` 直接 `UNSUPPORTED`。
- 输出恒为交错 RGBA：`JxlPixelFormat{4, UINT8|UINT16, NATIVE_ENDIAN, 0}`，`target_format` 只决定采样宽度（`IsSixteenBitFormat` 分派）；`JxlDecoderSetUnpremultiplyAlpha(TRUE)` 保证出直通 alpha（与 JP2/HEVC 路径一致），`JxlDecoderSetKeepOrientation(FALSE)` 让 `irot`/`imir` 之后是正立帧。
- 色彩不做 CMS 转换：不调用 `JxlDecoderSetOutputColorProfile`（0.11.1 没有 `JxlDecoderSetOutputColorProfile(dec, enc, target, channels)` 那种带目标的形态，且不装 CMS 时它只对 XYB 生效、对非 XYB 是空操作），样本留在码流自己的编码里，与 JP2 `colr`、HEVC 的处理保持一致；XYB（VarDCT）由 libjxl 自己的默认渲染给出 sRGB。
- 预算沿用 §6.3 的整帧规则：声明几何非零时按“四倍声明块”放宽，上限仍是 `kDefaultMaxTilePixels`，超了返回 `OUT_OF_MEMORY`（会话层 `NEEDS_PRETILE`）；`JxlDecoderImageOutBufferSize` 给出的大小必须与 `w*h*bpp` 完全相等，几何与 SizeHeader 不一致返回 `PLUGIN_ERROR`。`resolution_reduction` 只接受 `0` 与 `kJpegXlDcReduction`（见下节），其他值明确 `UNSUPPORTED`——除 DC 以外 JPEG XL 没有更低的分辨率层，不能静默返回整帧。
- CMake：`add_subdirectory(third_party/libjxl)` 静态编入（与 libde265/OpenJPH 同形），强制 `BUILD_SHARED_LIBS=OFF`、`JPEGXL_STATIC=ON`、`JPEGXL_ENABLE_SKCMS=ON`，关掉 tools/devtools/examples/benchmark/manpages/doxygen/JNI/sjpeg/OpenEXR/viewers/fuzzers/plugins/JPEGLI/JPEGLI_LIBJPEG/TRANSCODE_JPEG/tcmalloc/coverage；只链 `jxl_dec` + `jxl_threads`。libjxl 的嵌套子模块 brotli/highway/skcms 缺一个 configure 就会失败，所以顶层先检查 `brotli/CMakeLists.txt`、`highway/CMakeLists.txt`、`skcms/skcms.cc` 再决定是否建 target。
- 测试 `tests/jpegxl_test.cpp`：探测用例是合成 SizeHeader / 畸形 box，另有一条**真实位序黄金向量**（libjxl 为 40×24 无损 RGBA8 写出的 `FF 0A 05 08 …`，硬编码在测试里，不依赖 libjxl 是否编入）；像素用例用同一个库的 `jxl_enc` 编出无损码流（Modular、`uses_original_profile`、sRGB 编码），套 `jxlc` 容器后走适配器 `DecodeTile`，RGBA8 与 RGBA16 各一次逐字节比对，因此不需要外部 `.jxl` 夹具，也不需要 `cjxl`。16 位帧需要 level 10，libjxl 会因此写出容器（`MustUseContainer()`），测试先用 `StripContainer` 把 `jxlc`/`jxlp` 载荷取回来再装自己的容器，两条用例都走 `jxlc` 路径。
- **已修（位序）**：`ParseSizeHeader` 一度在真实码流上给出错误几何——libjxl 的 40×24 码流被读成 81 宽、121 高且 `ratio=4`。根因不是尺寸公式，而是**取位方向**：18181-1 的位流是字节内 LSB 优先，而当时复用了给 HEVC/AV1 用的 MSB 优先 `BitReader`（`src/parser/bit_reader.h`）。同一串 `FF 0A 05 08 …` 按 LSB 读得 `small=1`、`ysize/8-1=2`、`ratio=0`、`xsize/8-1=4`，正好 40×24；按 MSB 读得 `small=0`、`ysize-1=80`、`ratio=4`，于是 121×81——一个“看起来合理”的几何而不是错误。修法是新增 `src/parser/bit_reader_lsb.h`（`LsbBitReader`，API 与 MSB 版同形）并只让 JPEG XL 使用它，HEVC/AV1 的读取器保持不动。测试同步做到位：合成夹具的 `BitWriter` 改为 LSB 打包，新增真实位序黄金向量，`TestDecodeRoundTrip` 的 RGBA8/RGBA16 两条用例恢复启用——夹具由同一套代码读写，只有真实码流向量能守住这个坑。
- **尚未做**：预览帧（`PreviewHeader`/`JXL_DEC_PREVIEW_IMAGE`）、预算内内存金字塔、`jxli` 帧索引（多帧/动图）、ImageMetadata 的位深/alpha/preview 字段、group-selective。
测试为 `tests/jpegxl_test.cpp`（合成 SizeHeader 与畸形 box；不依赖 libjxl）。

**落地状态（第三步：DC 层，N-5）**

- 层表：`Level(0)` 是 SizeHeader 的几何，`Level(1)` 是 DC（`ceil(w/8) x ceil(h/8)`，宽高都 ≥ 8 时才建）。DC 不是预览帧，而是码流本身就带的 1:8 子采样，所以 `PREVIEW_AVAILABLE` 不置位，两层的 `flags` 都带 `NO_RANDOM_ACCESS`，且有 DC 层时都加 `RESOLUTION_LEVELS`；`SourceFlags` 仍是 `SINGLE_BLOCK | NO_RANDOM_ACCESS`。
- 取图：`DecodeTile(level=1)` 设 `resolution_reduction = kJpegXlDcReduction`（`decoder_backend.h` 里与后端共用的常量），后端用 `JxlDecoderSetProgressiveDetail(kDC)` + `JxlDecoderFlushImage` 拿到 DC 状态，再按 8×8 盒平均缩到 1/8（`ShrinkByEight`，边界块只平均存在的样本，所以非 8 倍数的画布不会把最后一行/列压暗；颜色与覆盖分别平均，避免透明像素渗色）。
- 输入方式：整帧路径仍是“一次 `SetInput` + `CloseInput`，`NEED_MORE_INPUT` 即截断”；DC 路径必须**分片喂入**——libjxl 会把已有字节的 section 全部解完，一次给全等于直接越过 DC、拿不到任何渐进事件。因此 DC 路径按 64 KiB 起步、逐次翻倍的切片喂码流，每次切片结束就试一次 flush（`JxlDecoderFlushImage` 内部要求 `HasDecodedDC()`，成功即 DC 完整），flush 成功就返回；全部字节喂完仍失败（Modular 无损没有 DC 步，或码流截断）才 `CloseInput` 走整帧解码再缩。
- **实测结论（诚实记录，别当快路径宣传）**：在本机 12.6 MP VarDCT 夹具上，DC 与整帧解码耗时相当（~310 ms 对 ~310 ms）。原因是 libjxl 没有 1/8 输出接口：flush 仍要填满**全分辨率**缓冲（`JxlDecoderImageOutBufferSize` 给的是整帧大小），所以 DC 省下的只是 AC 熵解码 + 逆变换，却要额外付一次整帧 upsample 与一次盒平均；而这块数据在本机夹具上位于码流尾部（flush 直到 4.7 MB/4.7 MB 才成功），分片喂入也没能提前停。DC 层的真实收益在**缓存与采样**：缓存像素降到 1/64、缩小视口不再按整帧采样，连续平移/缩放的成本随之下降；显存/内存占用不变，所以超出像素预算的源仍然是 `NEEDS_PRETILE`，DC 不能绕过预算。
- 混合（§8.2）：单块源的细层无法开窗，`PlanView` 只有在细层是瓦片网格、或细层整幅像素数不超过视口 4 倍时才混合同层级的下一层；否则缩小视口会为了锐度把整帧拉回来解码，正好抵消选粗层的意义。TIFF 金字塔（瓦片细层）与 J2K（多 tile）行为不变。
- 测试：`tests/jpegxl_test.cpp` 新增三条——Modular 无损夹具的 DC 逐像素等于 8×8 盒平均；VarDCT 夹具的 DC 几何正确且保住纵向梯度（flush 路径）；`Source::Open` + `PlanView` 在 1/12 缩放下选中 `level=1` 且 `blend_weight == 0`，`RenderView` 也不报 `LOD_BLEND`。


### 13.5 AVIF/HEIF 解码方案

**ISOBMFF 解析**

- 解析 `ftyp`（AVIF/AVIS、HEIC/HEIX/MIF1 等品牌）、`meta`、`hdlr`、`pitm`、`iinf`/`infe`、`iloc`、`iref`、`iprp`/`ipco`/`ipma`、`idat` 与 `mdat`。
- 读取 item 属性：`ispe`（尺寸）、`pixi`（位深/通道）、`av1C`/`hvcC`（codec 配置）、`colr`（nclx/ICC）、`clap`（裁剪）、`irot`（旋转）、`imir`（镜像）、`auxC`（alpha/辅助项）。
- `iloc` 支持 `construction_method` 0（文件偏移）与 1（`idat`）；2（item offset）首版返回不支持。所有 extent 偏移/长度做 64 位溢出与文件边界检查。
- `iref`：`dimg` 标识 grid 的 cell 顺序，`auxl` 标识 alpha/辅助项，`thmb` 标识主图的缩略项。grid item 载荷读取行/列数、输出宽高，校验 `cells == rows * cols` 且 cell 尺寸与输出尺寸一致。

**解码与合成**

- grid：每个 cell 是独立 AV1/HEVC 帧；建立 cell 网格到 level tile 的映射，视口只解码覆盖的 cell（必要时多解 1 圈边缘 cell 供滤波/裁剪），按 grid 位置拼合后应用 `clap`、`irot`、`imir` 和颜色转换。
- alpha：按 `auxl` 找到 alpha item；alpha 若为 grid 同样按 cell 解码，与主图在 shader/CPU 合成阶段合并；不把 alpha 当独立可见图层。
- 非 grid：单个 codestream 整帧，无精确 ROI；`thmb` 缩略项作为粗层（见下）。预算内整帧解码到缓存并建内存金字塔；超预算按 13.6 返回 `NEEDS_PRETILE`，不静默整幅解码。
- codec 后端：
  - AV1：CPU 用 dav1d；Windows 可用时优先 D3D12 Video，失败逐 cell 回退 dav1d；可选 NVDEC。
  - HEVC：CPU 解码器需单独完成许可证/专利评估（或使用系统/宿主提供后端）；Windows 驱动支持时优先 D3D12 Video，失败回退 CPU/返回明确不支持，不在首版静态捆绑未确认的 HEVC 实现。
- 序列/动图（`avis`、多 track）和非 alpha 辅助项首版不支持，返回明确诊断；首版只处理主静图。

**落地状态**：`src/format_isobmff.*` 已实现 `ftyp`/`meta`/`hdlr`/`pitm`/`iinf`/`infe`/`iloc`/`iref`/`iprp`/`ipco`/`ipma`/`idat`/`mdat` 解析、AVIF（`avif`/`avis` 品牌判定，序列品牌拒绝）与 HEIF（`mif1`/`heic`/`heix` 等）、非 grid 单帧、grid cell 映射为 level tile（`level.width/height` 为输出尺寸，`tile_width/height` 为 cell 尺寸）、`auxl` alpha 合并（颜色与 alpha 各取一次 tile 后在预乘空间合并）、`hvcC`/`av1C` 配置与 `iloc` v0/v1；`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、缺失/重复/非 alpha 辅助项、grid 载荷尾随字节与尺寸不匹配明确拒绝。`thmb` 已按预览层接入（见下）；非 grid 整帧解码受像素预算限制，超限返回 `OUT_OF_MEMORY`（会话层映射 `NEEDS_PRETILE`）。`PROBE`/`OPEN` 不解像素，不初始化 GPU；解码经 `BackendSet::DecodePixels`，AV1 走 dav1d、HEVC 走 libde265（或未来硬件后端）。

**落地状态（thmb 预览层，N-6）**

- **层表**：`iref` 的 `thmb` 是“缩略项 → 主图”的反向引用，所以按主图 `pitm` 去匹配目标端。命中的缩略项成为 **level 1**（`0` 仍是全分辨率主图/grid），几何取缩略项自己的 `ispe`，`tile_width/tiles_y` 全 0（整幅一块），flags = `NO_RANDOM_ACCESS | PREVIEW_AVAILABLE`；有该层时 `SourceFlags` 追加 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`，与 J2K 多分辨率层的口径一致。
- **取图**：`DecodeTile(level 1, 0, 0)` 只解这一个 item，不经 grid、不并 alpha，输出尺寸必须等于 `ispe` 声明，否则 `PLUGIN_ERROR`；`GetTileLocation` 同步返回该 item 的 extent。
- **收与不收**：缩略项是可选资产，任何一条不满足就**跳过**（源保持单层），不把整个文件判为坏：解不出来（item 缺失、受保护、类型不认识、本构建没有对应解码器）、尺寸不小于主图、或宽高比与主图相差超过 2%（编码器取整允许几像素的偏差）。
- **选层**：沿用 §8.1 的“取覆盖视口的最粗层”，缩略层 footprint 通常不是 2 的幂；`PlanView` 按 `min(w/base.w, h/base.h)` 判断，缩放比低于该值即选它。§8.2 的相邻层混合对它同样生效，但细层（全分辨率 grid 或单块主图）仍受 N-5 的 `fine_pull_bounded` 约束：单块主图整幅远超视口时不混合，grid 主图则按视口开窗混合。
- **不承诺的东西**：`thmb` 只提供**一张**低分辨率图，层间没有梯度，所以它省的是“缩小视口时的解码量”，不是“任意中间分辨率”；中间尺度仍由粗层放大 + AREA 采样承担。预览帧（JPEG XL 的 `PreviewHeader`）与本层无关，仍在 P2-4 剩余项里。
- **测试**：`tests/isobmff_test.cpp` 的 `TestHeifThumbnail` 用 master 2×2 grid（200×100）套一个 100×50 的 `thmb` item（与 cell 同一段码流，所以真的能解），断言两层、level 1 几何/codec/flags/不可分块、源标志含 pyramid+preview、`a quarter-size viewport` 选中 level 1 且不混合、渲染出非零像素、以及主图 grid cell 在缩略层存在时仍可解；另有“缩略项不小于主图则被忽略（仍是一层）”的负例。

**分期**：v0.4 支持 AVIF/HEIF grid（AV1 CPU + 可选硬件，HEVC 按许可策略）与非 grid 的预算内路径/缩略预览；超大非 grid 的预处理与持久化与 JXL 一起规划。

### 13.6 大图金字塔与降级策略

| 输入形态 | `DRAFT` | `NORMAL/HIGH` | 超预算 |
| --- | --- | --- | --- |
| BigTIFF tiled + SubIFD/多 IFD | 选低层或直接 tile | 选满足目标分辨率的最小层 | 返回覆盖范围与预算诊断 |
| BigTIFF stripped | 稀疏行带采样 | 行带解码 + 内存金字塔（13.2.1） | 按 6.3 明确降级/拒绝；行带超预算时不建层 |
| JP2/J2K/JPH | 低 resolution factor | tile + 选层 resolution factor | 仍按 tile 局部解码；不整幅解 |
| JPEG XL | preview/DC/低渐进层，`APPROXIMATE` | 预算内整帧缓存/内存金字塔；否则预瓦片 | `NEEDS_PRETILE`；不静默整幅解 |
| AVIF/HEIF grid | 抽样 cell 或 `thmb` 层 | 只解覆盖视口的 cell + 选层（`thmb` 为 level 1） | 减少并发 cell、降级或返回预算诊断 |
| AVIF/HEIF 非 grid | `thmb` 层/整帧低质量 | 预算内整帧缓存/内存金字塔；否则预瓦片 | `NEEDS_PRETILE` |
| JPEG/PNG | 6.3 稀疏采样 | 预算内整帧 | 6.3 受限降级 |

原则：

- 先走格式原生随机访问（tile、cell、resolution level），再走预览/渐进；任何「先整幅解码」都必须受单次预算约束并被缓存，不能变成每视口重复成本。
- 预瓦片（pretile）是显式能力：v0.4 只支持插件内预算允许的内存缓存/金字塔，磁盘旁路缓存与离线预瓦片工具由宿主约定（见第 15 节）；未就绪时用 `NEEDS_PRETILE` 让宿主提示用户，而不是假装支持无界十亿像素。
- `DRAFT` 的近似结果必须在 `IvpLoadViewInfo.flags` 标记 `APPROXIMATE`，`quality_achieved` 如实回填；`NORMAL/HIGH` 不得把近似结果当精确结果返回。反向也成立：`DRAFT` 若已拿到与 `NORMAL` 相同的结果（同一层、1:1、未上采样），**不**标记 `APPROXIMATE`（N-7）。

### 13.7 容器支持矩阵

| 容器 | 原生分块 | 原生金字塔/低分辨率 | 阶段 |
| --- | --- | --- | --- |
| BigTIFF（tiled） | 是 | SubIFD/多 IFD（视源而定） | v0.1 |
| TIFF（stripped） | 否 | 插件内存金字塔 1/2、1/4、1/8（13.2.1） | v0.3 |
| SVS / Aperio | 是 | 是 | v0.3 |
| OME-TIFF | 是 | 是 | v0.3 |
| DICOM WSI（JPEG / J2K / HTJ2K） | 是（帧=瓦片，`TILED_FULL`/`TILED_SPARSE`） | 单文件单层；多文件金字塔由宿主按层各开实例（13.2.3） | v0.4 ✅ |
| JP2 / J2K / JPH | codestream tile | DWT resolution levels | v0.3 |
| JPEG / PNG | 否 | 否 | 降级路径（受限，见 6.3） |
| JPEG XL（裸码流/容器） | 否（仅 preview/DC/渐进） | preview/DC/渐进 | v0.4 基础路径；group-selective 待 v0.5 评估 |
| AVIF/HEIF grid | 是（grid cell） | `thmb` 预览层（已接） | v0.4 |
| AVIF/HEIF 非 grid | 否 | `thmb` 预览层（已接） | v0.4（预算内/预处理） |

### 13.8 codec 与解码后端（Windows 首版优先）

| codec | Windows 硬件解码 | CPU 解码 | 阶段/备注 |
| --- | --- | --- | --- |
| 未压缩 | 直接上传/GPU 上传 | 直接视图 | v0.1；无需熵解码 |
| JPEG baseline | 无（`d3d11.h` 的 profile 全集与 `d3d12video.h`/`dxva.h` 都不含 JPEG/MJPEG，见 §7.2.1；NVJPEG 未引入） | stb（`decoder_stb.*`，块解码经 `decoder_cpu.*`） | JPEG 恒走 CPU；受 surface 上限约束 |
| JPEG progressive | 无（硬件连 baseline 都没有） | stb（同上） | 走 CPU |
| JPEG 2000 | 无通用 Windows 固定功能 | OpenJPEG（已接，§7.3.3） | v0.3 CPU；后续评估 GPU Compute |
| HTJ2K | 无通用 Windows 固定功能 | OpenJPH（已接，§7.3.4，整层解码 + 裁剪） | v0.3 CPU；后续评估 GPU Compute |
| Deflate/zlib | 无通用硬件 | zlib（系统库或 `third_party/zlib` 子模块） | v0.2 CPU |
| LZW/PackBits | 无通用硬件 | 自研解压 | v0.2 CPU |
| JPEG-LS | 无通用硬件 | 待选 CPU 实现 | v0.4 |
| JPEG XL | 无通用固定功能 | libjxl | v0.4 整帧/预览/预算内金字塔；v0.5 评估 group-selective |
| AV1（AVIF 单帧/grid cell） | D3D12 Video（驱动支持时）；可选 NVDEC | dav1d（已接，见 §7.3.2） | v0.4；grid 可逐 cell 回退 |
| HEVC（HEIF 单帧/grid cell） | D3D12 Video（驱动支持时）；可选 NVDEC | libde265（已接，见 §7.3.1） | v0.4 按许可策略接入（当前静态依赖 LGPL-3.0） |
| PNG | 无通用固定功能 | CPU（stb） | 非十亿像素主路径 |

说明：硬件支持以运行期能力探测为准，不以 codec 名称静态假定；任何一行在探测失败或单块失败时都必须能回退 CPU。

**第三方依赖与许可证（拟）**：OpenJPEG（BSD-2）、OpenJPH（BSD-2）、libjxl（BSD-3）、dav1d（BSD-2，已静态链入 `third_party/dav1d`，AV1 专利授权另见上游 `doc/PATENTS`）、zlib（zlib License，已静态链入 `third_party/zlib`，仅系统无 zlib 时启用）、libjpeg-turbo（BSD-3）；libheif（LGPL-3.0，未引入）/libde265（LGPL-3.0，已静态链入 `third_party/libde265`，发布需提供可替换/重链接途径）；HEVC 专利许可与上线地区策略单独确认。实际以 vendored 版本的 LICENSE 为准。

## 14. 性能目标

| 指标 | 目标 | 度量方式 |
| --- | --- | --- |
| 冷启动首屏（4K 视口，~12 块 512²） | CPU 路径 ≤ 120 ms；硬件路径目标 ≤ 80 ms | 从 `READ_VIEW` 到视口回传 |
| 视口传输量 | 恒为 `dst_w × dst_h × bpp`，与源图分辨率无关 | 4K RGBA8 33.2 MB 为例；共享区零拷贝 |
| 缩放/平移缓存命中帧 | 合成 + 回读目标 ≤ 16 ms（p95，4K 视口、瓦片已缓存） | 共享内存路径实测；960M 上按窗口量：720p/1080p/1440p 窗口 4.4 / 8.1 / 13.2 ms 达标，4K 窗口 23.4 ms 未达标（带宽线，见 §8.4.1） |
| 缩放细化帧 | 低层立即帧 ≤ 50 ms；高层细化 ≤ 200 ms | 手势提交到画面稳定 |
| 层切换（LOD） | ≤ 200 ms | 切到小一层后的首帧 |
| 单块 JPEG 解码吞吐 | 硬件路径目标 ≥ 2× 同机 CPU 单线程；CPU 路径 ≥ 100 Mpx/s 输出（单线程，4 核可用时近似线性到 3×） | bench，含回读/转换成本 |
| 硬件回退正确性 | 硬件路径与 CPU 参考解码在验收容差内一致 | 逐块与逐视口比对 |
| 常驻内存 | CPU ≤ 缓存预算 + 32 MB；GPU ≤ 显存预算 + 64 MB 开销 | 峰值采样 |
| 索引建立 | ≤ 50 ms/层（3.8 万瓦片） | 首次 `READ_TILE`/`READ_VIEW` 前完成 |
| 长时稳定性 | 连续平移/缩放 30 min 内存/显存不增长 | 稳定性回归 |

## 15. 与宿主侧的待定项

1. **发现机制**：宿主怎么知道某文件应该走 loader 插件？倾向于「`PROBE` 成功即可用」，但需要 `ImageViewLib` 提供不解码像素的能力查询，或宿主按扩展名 + magic 试探后调 `PROBE`。
2. **契约归属**：已定——loader 语义留在 vendor 空间，但契约本身已上收到 SDK 1.4.0 的 `include/imageloader/loader_contract.h`，宿主与插件编译同一份声明。后续字段/枚举追加走 SDK 侧提交并升 `IVP_LOAD_CONTRACT_VERSION`，本仓库只升 pin，不再自带契约头。
3. **金字塔持久化**：是否允许插件写 `.ivptile` 旁路缓存（会改变「插件不写盘」约束），需要宿主侧的缓存目录约定。
4. **内存/显存预算来源**：已落地——契约 v3 由宿主经 `OPEN`/`SET_BUDGET` 下发，插件只做下限保护并在 `INFO` 回真实值与峰值；剩下未定的是显存探测与多进程共享预算（由宿主统一编排）。
5. **色彩管理**：ICC、传递函数、线性/非线性空间中的滤波精度放在 loader 还是 `imagegl-plugin`，需要和宿主显示路径一起定；当前请求只保留 `color_space` 字段。
6. **硬件后端策略**：D3D12 与 NVDEC 的默认优先级、NVDEC/NVJPEG 是否默认启用、驱动黑名单与探测超时，需要在 v0.2 基准测试后定稿。
7. **跨进程 GPU 共享**：当前最终视口必须回读共享内存；是否需要 GPU 纹理/外部内存共享扩展，取决于宿主合成路径与 4K/8K 帧率实测。
8. **视口契约细节**：`NATIVE_CROP` 与 `ALLOW_UPSCALE` 的宿主使用流程、渐进式 UI 如何组织 `view_id`、是否返回局部更新矩形，需要与宿主 App 联调确认。
9. **自建金字塔**：已落地 stripped TIFF 的内存路径（13.2.1，按行带盒式降采样，仅内存、不写盘）；尚未定的是临时存储/持久化（与第 3 条合并考虑），以及单块 JPEG 是否共用同一套合成逻辑。
10. **无原生随机访问格式的预处理**：JPEG XL 与非 grid AVIF/HEIF 的预瓦片由谁生成、是否允许离线工具/旁路缓存、`NEEDS_PRETILE` 的宿主 UX；v0.4 先在预算内建内存金字塔，v0.5 再评估 group-selective 与持久化。
11. **HEVC 解码依赖与专利**：CPU 解码库选择（系统 MFT/可选第三方库）、许可证、是否静态链接、硬件不可用时的行为，需要在 v0.4 前确认。
12. **JPEG XL group-selective**：是否采用自研 codestream 索引/内部 API 及其维护成本，待 v0.5 验证后再定。

## 16. 分期与验收

| 阶段 | 状态 | 范围 | 验收 |
| --- | --- | --- | --- |
| v0.1 | ✅ 已完成 | 契约 v2：`PROBE` / `OPEN` / `INFO` / `READ_TILE` / `READ_VIEW` / `PREFETCH` / `CLOSE`；BigTIFF tiled；CPU 解码；CPU 视口采样与共享内存输出；单线程；无缓存 | 32K×32K 测试图，随机视口与 `READ_TILE` 均与参考解码逐像素一致；4K 视口输出只含目标尺寸像素，越界/边缘/旋转正确 |
| v0.2 | ✅ 已完成：多线程、预取/取消、CPU 回退、预算下发、后端接缝、`QUERY_SIZE`（`PROBE`/`INFO`/`READ_TILE`/`READ_VIEW` 五处，探测不动手势代次与后端偏好，见 §4.4）、GPU 合成与采样（NEAREST 与 BILINEAR 的着色器核 + 回读：NEAREST 与 BILINEAR 在 1:1 逐字节等于 CPU 核，含 alpha 的放大场景实测 0 字节差，见 §8.4.1）都已落地；GPU 纹理 LRU 按方案 B（硬件瓦片不入缓存、允许重复解码）不落地；缩小的 AREA 盒式核仍留在 CPU（GPU 化列入 v0.3 候选）；硬件解码只到”真解一帧、默认不声称” | Windows 硬件解码（D3D12 Video，HEVC/AV1 单帧——D3D/DXVA 没有 JPEG profile，JPEG 恒走 CPU，见 §7.2.1；可选 NVDEC/NVJPEG）；GPU 合成与采样；GPU 纹理 LRU + CPU 缓存；`QUERY_SIZE`；多线程；预取/取消；CPU 回退 | 硬件路径像素在容差内与 CPU 参考一致；强制设备丢失/驱动失败可回退 CPU；视口传输量与首屏、命中指标达标；CPU/GPU 峰值在预算内 |
| v0.3 | ◐ 部分：LOD 选层、相邻层混合、`NATIVE_CROP`、stripped TIFF 金字塔、SVS/OME-TIFF/DICOM WSI、JP2/J2K/JPH 与内嵌 J2K/HTJ2K 都已接；GPU 视口合成的第三个核 AREA（缩小时的盒式核）已落地（4×4 抽头 2048²→512² 整帧 77.4 → 46.3 ms，逐字节等于 CPU 核，见 §8.4.1），4K 口径的稳态基线也已固定成 bench 项（`--compose-cache --compose-reps`：4K 1:1 BILINEAR 310–316 → 23–27 ms，4K→960×540 76–77 → 12.9–13.9 ms），一次 `READ_VIEW` 的解码与采样耗时自契约 4 起分开上报（`IvpLoadViewInfo.decode_us`）；**缺**渐进细化（先 DRAFT 再补细节） | LOD 选层与相邻层混合、渐进细化与 `NATIVE_CROP` 放大；stripped TIFF 金字塔；SVS / OME-TIFF / DICOM WSI；JP2/J2K/JPH 与内嵌 J2K/HTJ2K CPU 解码 | 十亿像素 SVS 可流畅平移/缩放；缩小时不读取 level 0；J2K/HTJ2K 只解视口 tile/分辨率层；连续操作 30 min 内存/显存不涨 |
| v0.4 | ◐ 部分：AVIF/HEIF（含 grid、alpha、`thmb` 预览层）、JPEG XL 整帧与 DC 1/8 层、统计与调优已做；**缺** JPEG XL 预览帧与 ImageMetadata、JPEG-LS、J2K/HTJ2K GPU Compute | AVIF/HEIF grid 与非 grid 预算内路径；JPEG XL 整帧/预览与预算内金字塔；JPEG-LS；J2K/HTJ2K GPU Compute 评估；统计与调优 | grid 按 cell 逐块解码且硬件失败可回退；JXL 近似帧带 `APPROXIMATE`、超预算返回 `NEEDS_PRETILE`；指标回归与长时稳定性 |
| v0.5 | 未开始 | JPEG XL group-selective 验证、预瓦片持久化/离线预处理工具、AVIF/HEIF 自动金字塔、更多 codec | group-selective 与参考解码在容差内一致；预瓦片流程有端到端验收与许可证记录 |

## 17. 目录与构建规划

```text
src/loader_plugin_entry.cpp     ivPluginGetApiV1 + opcode 分发 + 版本校验
src/source.cpp/.h               容器探测、索引、句柄表
src/format_tiff.cpp/.h          BigTIFF/TIFF IFD/SubIFD 与 tile 索引
src/format_jpeg2000.cpp/.h      JP2/J2K/JPH box 与 codestream/tile-part 索引
src/format_jpegxl.cpp/.h        JXL 容器/码流索引、预览与渐进策略
src/format_isobmff.cpp/.h       AVIF/HEIF ISOBMFF、grid 与 alpha item 解析
src/decode/decoder_backend.h       解码后端接口、能力探测与选择
src/decode/backend_select.cpp/.h   后端注册、首选排序、逐候选尝试与回退计数
src/decode/decoder_cpu.cpp/.h      CPU 公共像素规整、未压缩/Deflate/LZW/JPEG
src/decode/decoder_stb.cpp         stb 单块 JPEG/PNG 字节解码
src/decode/decoder_tiff_codecs.cpp TIFF 压缩块解码原语
src/decode/decoder_openjpeg.cpp/.h JPEG 2000 CPU 后端
src/decode/decoder_openjph.cpp/.h  HTJ2K CPU 后端（整层解码，tile 由适配器裁剪）
src/decode/decoder_libjxl.cpp/.h   JPEG XL CPU 后端
src/decode/decoder_dav1d.cpp/.h    AV1 CPU 后端
src/decode/decoder_hevc_cpu.cpp/.h HEVC CPU 后端（libde265）
src/decode/decoder_hevc.cpp/.h     HEVC CPU/系统后端（按许可策略可选）
src/decode/decoder_d3d12.cpp/.h    Windows D3D12 Video 硬件解码（唯一硬件后端，含提交与回读）

src/decode/decoder_nv.cpp/.h       NVDEC/NVJPEG 可选后端
src/parser/bit_reader.cpp/.h       MSB-first 位读取与 NAL 切分（HEVC/AV1）
src/parser/bit_reader_lsb.h        LSB-first 位读取（JPEG XL 专用，字节内先读位是最低位）
src/parser/hevc_headers.cpp/.h     无 DXVA 依赖的 SPS/PPS 解析（始终编译）
src/parser/hevc_parser.cpp/.h      HEVC 访问单元解析与 DXVA 参数填充
src/parser/av1_parser.cpp/.h       AV1 OBU/序列头/帧头/tile group 解析（已落地，`imageloader_av1_test` 覆盖）
src/decode/av1_dxva.cpp/.h        DXVA_PicParams_AV1 / DXVA_Tile_AV1 填充（仅 Profile 0 / 8-bit / 4:2:0）
src/gpu_context.cpp/.h             实例级 GPU 设备、队列、staging/回读
src/viewport_renderer.cpp/.h    选层、覆盖计算、GPU 采样/缩放/色彩、视口输出
src/tile_cache.cpp/.h           GPU 纹理 LRU + CPU 瓦片/回读缓存与统计
src/thread_pool.cpp/.h          解码、预取与拷贝调度
shaders/                        视口采样、缩放、YUV→RGB、格式转换着色器
third_party/image-plugin-sdk    SDK 子模块，pin 到 sdk-v1.6.0（契约头在此）
```

构建约束（与 `imagegl-plugin` 保持一致）：C++17、CMake ≥ 3.16、MSVC 使用静态 CRT `/MT`、`/utf-8 /W3`；子模块未检出时在 configure 阶段用 `FATAL_ERROR` 明确提示 `git submodule update --init --recursive`，不要留到链接期报缺符号。Windows 首版构建可选启用 D3D12 后端；未启用或非 Windows 平台编译 CPU 路径与空后端桩，保证同一套契约可构建。第三方格式/解码库按阶段用 CMake 选项启用（JPEG/Deflate → J2K/HTJ2K → JXL/AVIF/HEIF），未启用时 `PROBE`/`OPEN` 明确回报不支持，不留半链接状态；发布包附带对应 LICENSE 与专利说明。

## 18. 实现现状与后续修改计划

> 核对基线：`558c9a6`（N-11e 收口后）；`build`（CPU-only）与 `build-d3d12-ninja`（`-DIMAGELOADER_WITH_D3D12=ON`）两套构建 `ctest` 均 **8/8** 通过。首版基线 `d458eac`（v0.1 CPU 路径）当时是 `ctest` 2/2，仅作历史对照。本节记录「代码现在是什么样」与「下一步改什么」，与第 17 节的文件规划互补：本节按差距排序，完成后回写到上方分期表。P0-1（线程池 + 异步预取 + 视口并行）、P0-2（`view_id` 代次丢弃）、P0-3（相邻层混合）、P0-4（`imageloader_bench` 大图基准）、P0-5（畸形输入收紧）、P0-6（宿主下发内存预算）、P1-6（采样网格化）与 P1-1（解码后端接缝）已落地并提交；P1-9（采样目标行并行）已落地。

### 18.1 已落地（对照第 17 节）

| 设计位置 | 实际文件 | 说明 |
| --- | --- | --- |
| 入口与分发 | `src/loader_plugin_entry.cpp`、`src/loader_session.h/.cpp`、`src/loader_contract_names.h/.cpp` | 唯一导出符号、`IVP_CAP_VENDOR` 握手、七个 vendor op、句柄表、`cancel` 记录、error_text |
| 数据源 | `src/file_reader.*`、`src/source.*` | 有界 `ReadAt`、容器识别、按句柄共享 `Source`、CPU 瓦片缓存与统计 |
| TIFF | `src/format_tiff.*`、`src/decode/decoder_tiff_codecs.cpp` | classic/BigTIFF、IFD/SubIFD、tiled/stripped、none/PackBits/LZW/Deflate（zlib：系统库优先，否则 `third_party/zlib`）、Predictor 2、Planar 1/2、调色板、8/16 位、JPEG tile + `JPEGTables`；只做块定位与 predictor/planar 交织，熵解码走后端接缝 |
| 解码后端 | `src/decode/decoder_backend.h`、`src/decode/backend_select.*`、`src/decode/decoder_cpu.*`、`src/decode/decoder_hevc_cpu.*`、`src/decode/decoder_d3d12.*` | `IDecodeBackend`（`DecodeBytes` / `DecodePixels` 两条能力轴）、`BackendSet` 注册与首选排序、逐候选尝试与回退计数、`CanDecodePixels`/`HasAcceleratedCodec`；当前注册 CPU（字节流 + JPEG）、D3D12（只在 `IMAGELOADER_WITH_D3D12` 下注册；设备/profile/逐块能力判定 + 真实提交，HEVC/AV1 各自收在 `IMAGELOADER_D3D12_DECODE_HEVC`/`IMAGELOADER_D3D12_DECODE_AV1` 之后，默认都不声称，见 §7.2.2）、libde265 HEVC 软解、dav1d AV1 软解、OpenJPEG JPEG 2000 软解、OpenJPH HTJ2K 软解。INFO 的 `backend_active` 取自 `LastBackend()`、`hardware_fallbacks` 取自 `Fallbacks()`、`IVP_LOAD_CAP_HARDWARE_DECODE` 由已注册后端推导 |
| 单块格式 | `src/format_single.cpp`、`src/decode/decoder_stb.cpp` | JPEG/PNG 头解析（PNG `tRNS` 报 alpha），像素解码延迟到 `READ_TILE`/`READ_VIEW` |
| 裸 HEVC | `src/parser/hevc_headers.*`、`src/parser/hevc_parser.*`、`src/format_hevc.cpp`、`src/decode/decoder_hevc_cpu.*` | `.265/.hevc` Annex B 单图：`PROBE`/`OPEN` 在有界前缀里读 SPS（`hevc_headers` 不依赖 DXVA，始终编译；`hevc_parser` 仍只随 D3D12 构建），解码走 `BackendSet::DecodePixels(HEVC)`，无随机访问与整块预算约束同单块格式 |
| JPEG 2000 头与索引 | `src/format_jpeg2000.*` | JP2 box / 裸 codestream 识别、`SIZ`/`COD` 解析、SOT tile-part 索引；DWT 分辨率层映射为契约层（尺寸与 tile 同比减半，`footprint = 2^r`），`PROBE`/`OPEN` 只读 marker 头。像素路径已接 OpenJPEG（见下一行），无后端时 `DecodeTile` 明确 `UNSUPPORTED`（见 §13.3 落地状态） |
| JPEG 2000 像素 | `src/decode/decoder_openjpeg.*` | OpenJPEG 后端（`Kind=CPU`，只声称 `IVP_LOAD_CODEC_JPEG2000`）：适配器拼“主头 + 该 tile 的 tile-part + `EOC`”迷你码流，`opj_get_decoded_tile` 按 `tile_index` 取单 tile、`opj_set_decoded_resolution_factor` 按层降分辨率；`DecodeBlockRequest` 为此新增 `resolution_reduction`/`tile_index` 两个 wavelet 专用字段；分量 1/2/3/4、位深 ≤16、子采样上采样与 `RGBA8`/`RGBA16` 输出见 §7.3.3 |
| HTJ2K 像素 | `src/decode/decoder_openjph.*` | OpenJPH 后端（`Kind=CPU`，只声称 `IVP_LOAD_CODEC_HTJ2K`）：无 tile/ROI 选择，故适配器按 `(level, format)` 缓存“整层缩小图”（`restrict_input_resolution(r, r)`），tile 由 `(tx,ty)` 裁剪得到；层像素超 `max_pixels` 或码流超 `kMaxSingleImageBytes` 时 `OUT_OF_MEMORY` → 会话层 `NEEDS_PRETILE`，不静默整幅解码；只支持 4:4:4 与位深 ≤16，见 §7.3.4 |
| JPEG XL 头与容器 | `src/format_jpegxl.*` | 签名 box / 裸 codestream `FF 0A` 识别、box 遍历（length 校验 + `jxll` 级别 + `jxlc`/`jxlp` 取码流）、SizeHeader 按 18181-1 的 LSB-first 位序解析（`small` 形式 `(u(5)+1)*8`、一般形式 2 位选择器 + 9/13/18/30 位偏置值、`ratio` 按固定比例表导出宽度；不得复用 HEVC/AV1 的 MSB 读取器）；建模为单块无随机访问的两层（全分辨率 + DC 1/8），`PROBE`/`OPEN` 不解 group，无 libjxl 后端时 `DecodeTile` 明确 `UNSUPPORTED`（见 §13.4 落地状态） |
| 视口 | `src/view_renderer.*`、`src/pixel_format.*` | 选层、最近邻/双线性/AREA、旋转与翻转、`NATIVE_CROP`、`ALLOW_UPSCALE`、越界、`PARTIAL`、`NO_CACHE`、可选元数据；相邻层混合（`LOD_BLEND`，按 `log2(footprint)` 加权、预乘 alpha 混合）；采样直接写宿主输出缓冲（按宿主 stride，行尾 padding 不动） |
| 缓存 | `src/tile_cache.*` | CPU LRU（512 MiB，单块 > 预算/8 不入缓存） |
| 调度 | `src/thread_pool.*`、`src/loader_session.*` | 每 Session 一个工作池（`clamp(hw-1,1,8)`）；`READ_VIEW` 的缺块在池里并行解码、主线程按 `(level,tx,ty)` 聚合，采样阶段再按目标行带投回同一个池（P1-9）；`PREFETCH` 改为投递队列（128 MiB 预算截断）而非在 `invoke` 线程解码；`view_id` 代次（单调递增）落地：过期视口丢块并报 `PARTIAL`，排队中的预取随新代次提前结束 |
| 测试与流水线 | `tests/contract_test.cpp`、`tests/decode_test.cpp`、`tests/bench_view.cpp`、`tests/bench_hardware.cpp`、`scripts/build_windows.cmd`、`.github/workflows/ci.yml` | 契约一致性与 TIFF/PNG/JPEG/视口 fixture；三平台编译 + 原生平台跑测试；`imageloader_bench`（`IMAGELOADER_BUILD_BENCH=ON`）生成合成大图并量首屏/命中/传输量，`imageloader_hw_bench`（`IMAGELOADER_BUILD_HW_BENCH=ON` 且 D3D12）把一块拆成 fresh/warm/borrow 三形态并带字节哈希，两者都不进 CTest |

### 18.2 差距与优先级

**P0（v0.1 收尾与正确性，先做）**

| 编号 | 差距 | 依据 | 落点 |
| --- | --- | --- | --- |
| P0-1 ✅ | `PREFETCH` 在 `invoke` 线程同步解码；`Source::GetTile` 持锁解码，瓦片不可并行 | §8.5、§10 | 已完成：`src/thread_pool.*`（`Post`/`RunParallel`，worker 内调用退化为内联，避免自死锁）；`source.*` 去掉粗粒度锁，`format_tiff` 只锁索引、`decoder_stb` 只锁 stb 全局失败原因；`Prefetch` 投递队列并返回 `deferred`，`JobTracker` 让 `CLOSE` 等预取 job 释放文件后再返回 |
| P0-2 ✅ | `view_id` 未参与调度：无代次比较、无过期工作丢弃与请求合并 | §5、§8.5 | 已完成：`loader_session.*` 的 `ViewGeneration`（`Begin` 单调、`IsCurrent(0)` 恒真）记录宿主手势；`view_renderer` 在 `decode_one` 与采样循环里检查 `superseded`，丢掉的瓦片计入 `tiles_missing` 并置 `IVP_LOAD_INFO_PARTIAL`；`PREFETCH` job 带排队时的代次，新代次到来即提前结束 |
| P0-3 ✅ | 相邻层混合（`IVP_LOAD_INFO_LOD_BLEND`）与渐进细化未实现 | §8.2、§8.5 | 相邻层混合已完成：`PlanView` 在 `footprint > 1` 且存在更细层时给出 `blend_level` 与 `log2(footprint)` 权重；`RenderView` 双层取块（槽位带层号）、按层采样后在预乘空间混合，INFO 只按实际执行结果置 `LOD_BLEND`。渐进细化（先出 DRAFT 再补细节）仍未做 |
| P0-4 ✅ | 缺大图验收与基准：无 32K×32K 生成器、无首屏/命中帧/传输量度量 | §14、§16 | 已完成：`tests/bench_view.cpp` + `imageloader_bench`（`-DIMAGELOADER_BUILD_BENCH=ON`，不进 CTest）。流式生成合成 tiled BigTIFF（`--size/--width/--height/--tile`，默认 32768×32768 / 256，约 3.2 GiB），先查可用空间并在不足时明确拒绝；随后量 `OPEN`（含同文件二次 `OPEN` 以区分冷页读入与索引构建）、逐视口 `READ_VIEW` 的 p50/p95/max、`tiles_hit/decoded/missing`、`source_bytes` 与吞吐，最后用 1:1 `NEAREST` 小窗对照生成公式抽查像素。实测（32768²、16384 块、3.0 GiB 源、1920×1080 输出、8 个视口）：`OPEN` 冷 215 ms / 暖 0.20 ms（冷值来自刚写完文件的回读，索引构建本身可忽略）；1:1 首屏 260 ms，4× 缩小时 1.67 s；总读盘 287 MiB、命中率 0.9%。耗时几乎全部在逐像素采样（≈125 ns/px，与目标像素数成正比，瓦片解码只占小头；`last_view_us` 3.1 ms 只是缓存命中帧本身）→ 采样热路径（每抽头一次 `unordered_map` 查表 + 每通道解码 + 预乘）是下一个优化目标；该热点已在 P1-6 按网格化瓦片指针 + 游标 + 提公因子降到位（同上表 P1-6 行的实测对比） |
| P0-5 ✅ | 畸形输入覆盖不足：SubIFD 环、`tiles_x*tiles_y` 上限、64 位偏移溢出、声明尺寸不一致 | §12 | 已完成：`file_reader` 的 `ReadVector` 先校验区间再 `resize`（谎报字节数不再先分配再失败）；`format_tiff` 对 `tiles_x*tiles_y*planes` 施加 `kMaxIndexEntries` 上限；测试新增 IFD 环、SubIFD 环 / 越界、4G×4G 声明尺寸、越界瓦片偏移、谎报瓦片字节数五类 fixture |
| P0-6 ✅ | CPU 缓存预算写死 512 MiB、GPU 预算恒 0，宿主无法下发 | §9、§15.4 | 已完成，契约先走 SDK：`IVP_LOAD_CONTRACT_VERSION` 升 3（`sdk-v1.4.0`）新增 `IvpLoadOpenRequest`（`OPEN` 可选负载，缓存在 `OPEN` 里构造）、`IVP_LOAD_SET_BUDGET` + `IvpLoadBudgetRequest`（运行期调整，缩小时立即按 LRU 淘汰）、能力位 `IVP_LOAD_CAP_HOST_BUDGET`（握手只比 ABI 版本，宿主必须查位而不是猜版本）、`IvpLoadInstanceDesc` 追加 `cpu_peak_bytes`/`gpu_peak_bytes`（120→136 字节）。本仓库：`Source::Open`/构造接收预算并 `SetCpuBudget`（下限 `kMinCacheBytes` = 32 MiB，按 1920×1080 单视口工作集 ≈23 MiB 加预取与 LOD 混合推出）、`TileCache::SetBudget`/`PeakBytes`、`Session::SetBudget` 与 `FindSlot`、INFO 回真实预算与峰值、预取队列改为 `预算/4`（下限 8 MiB）。预算越界一律抬到下限而非报错（宿主以 INFO 为准），格式错误仍是 `INVALID_ARGUMENT`。实测 `imageloader_bench --budget 24`（4K 图、6 视口）：预算被抬到 32 MiB 后缓存稳定封顶 32.0 MiB、无 OOM，命中率随之下降；未下发预算时仍是 512 MiB。GPU 预算进契约并在 INFO 回传，但要等 P1-2/P1-4 的后端才会真正花掉 |

**P1（v0.2 硬件与并行）**

| 编号 | 差距 | 落点 |
| --- | --- | --- |
| P1-1 ✅ | 无解码后端抽象：解码固定在 `FormatAdapter::DecodeTile` 内，§7.1 的选择/回退矩阵无处安放 | 已完成（纯重构，像素算术零改动）：`decoder_backend.h` 新增 `DecodeBlockRequest`（codec/压缩数据/JPEGTables/几何/目标格式/像素上限）与 `IDecodeBackend`，两条能力轴 `SupportsBytes`+`DecodeBytes`、`SupportsPixels`+`DecodePixels`；`decoder_cpu.*` 把原 `DecodeTiffBlock`（codec→TIFF 压缩码：PackBits 32773 / LZW 5 / Deflate 8 / none 1）与 `format_tiff` 里的 stb JPEG 解码（JPEGTables 合并失败后重试裸块、解码尺寸与声明不符即报错、`WriteRgba16` 逐像素转换）整体搬入；`backend_select.*` 的 `BackendSet` 注册 CPU、`Ordered()` 按首选后端排序（CPU 恒为末位）、`DecodeBytes`/`DecodePixels` 逐候选尝试并只在“非 CPU 声称支持后失败”时计 `Fallbacks()`。`format_tiff` 只做压缩块定位与 predictor/planar 交织，两处接点改走 `BackendSet`，且 `TiffAdapter` 非拥有式借用 `BackendSet*`；`Source` 持 `shared_ptr<BackendSet>`（生命周期长于 adapter），`Source::SetPreferredBackend`/`LastBackend` 暴露会话级首选，`Stats().hardware_fallbacks` 改从 `BackendSet::Fallbacks()` 取。单块 JPEG/PNG 仍直调 stb（整幅解码，不属瓦片块语义）。验证：`/WX` 编译零告警、`ctest` 2/2、`imageloader_bench --size 4096 --views 6` p50 151.2 ms / 均值 217.5 ms / `tiles_decoded` 226 / 读盘 42.38 MiB，与重构前一致（证明只是搬家）。当前限制：`preferred_backend` 是会话级提示（last-writer-wins），`HARDWARE`/`GPU_COMPUTE` 尚无实现，会落到 CPU 并计回退 |
| P1-2 ✅ | 无 GPU 上下文与 D3D12/NV 后端 | 已完成 D3D12 一条硬件路径（D3D11 于 N-11c 物理删除）：`src/gpu_context.{h,cpp}` 建进程内共享的无界面 `ID3D12Device` + `ID3D12VideoDevice`（不借宿主上下文），提供 adapter 名称/vendor/device id、`HasProfile(codec)`、`DecodeSupport(codec,w,h,tier&,error&)`（`D3D12_FEATURE_VIDEO_DECODE_SUPPORT` 按块几何问驱动）、GPU 字节计账与 `MarkLost()`；`src/decode/decoder_d3d12.{h,cpp}` 的 `D3d12Backend` 以 `IVP_LOAD_BACKEND_HARDWARE` 注册，提交链为 decoder/heap/视频命令列表/围栏/按 plane 回读 + NV12→RGBA（细节见 §7.2.2）；`IDecodeBackend` 的 `Available()`/`Claims()` 让 `BackendSet::Ordered()` 排序前剔除不可用后端，`HasAcceleratedCodec(codec)` 支撑 INFO 的能力位；`Source::HasHardwareBackend()` 按本源各层 codec 判定，`IvpLoadInstanceDesc.gpu_peak_bytes` 接真实计账；CMake `IMAGELOADER_WITH_D3D12`（默认 OFF、非 Windows `FATAL_ERROR`、链接 `d3d12 dxgi dxguid`）加 `IMAGELOADER_D3D12_DECODE_HEVC`/`IMAGELOADER_D3D12_DECODE_AV1` 两个 per-codec 开关（默认 OFF）。实证：D3D12/DXVA 全库无 JPEG profile，Intel HD 530 枚举 35 个 profile 无一 JPEG，故 JPEG 恒走 CPU；UHD 630 的 D3D12 Video 可用（HEVC Main、tier 2），256×144 HEVC 静帧真解出一帧，与 libde265 的 Y 均值 117.70 对 117.91、整幅 `mean |delta|` 6.07（该 6.07 / 最差 40 已在 N-11e 归因为色度换算误用 BT.601 整数表并修掉；修后在同一台 UHD 630 上复跑 256×144 与 128×72，两条路径均 `mean |delta| 0`，见 §7.2.5；开关因覆盖面积不足仍默认 OFF）；`decode_test` 在 `IMAGELOADER_HAS_D3D12` 下断言探测自洽、不声称与直调 `UNSUPPORTED`。两套构建（CPU-only / `-DIMAGELOADER_WITH_D3D12=ON`）`/WX` 零告警、`ctest` 8/8。未做：AV1 的 D3D12 提交在真硬件上验证（本机无 Profile 0）、NVDEC/NVJPEG、GPU 采样 shader、Main10/4:2:2/4:4:4 的硬件路径（NV12 门之后恒走 CPU，见 §7.2.2） |
| P1-3 ✅ | 共享内存输出缺位：`IVP_LOAD_CAP_SHARED_OUTPUT` 不置位，输出只走普通缓冲 | 已完成：`RenderView` 改为收 `uint8_t* dst + size_t dst_stride`（保持原 `std::vector` 重载只作测试便捷封装），采样循环逐行直接写宿主缓冲区，`Session::ReadView` 删掉“私有 `std::vector` + 逐行 `memcpy`”的中间层，按 `out->desc.stride`（缺省 `out_width*bpp`）落笔；`FillInstanceDesc` 置 `IVP_LOAD_CAP_SHARED_OUTPUT`（输出本就写在宿主给的地址上，含 shared arena）。越界与对齐：`dst_stride < out_width*bpp` 或空指针返回 `INVALID_ARGUMENT`，行尾 padding 保持原样不写；被新代次取代而提前退出时，未采样的尾部行显式清零，避免把 arena 里的旧内容当成本帧像素返回（仍是 `IVP_LOAD_INFO_PARTIAL`）。`decode_test` 新增三条断言：带 padding 的步幅渲染结果与 vector 路径逐字节一致且 padding 不变、被取代时尾部行被清零、两种路径的瓦片计数一致。耗时基本不变（4K/6 视口 p50 150.7→151.3 ms、均值 216.3→220.3 ms，属噪声：删掉的只是一次 ≈8 MB 的 `memcpy`），收益是每帧少一次整幅视口分配与拷贝 |
| P1-4 ◐ | 无 GPU 纹理 LRU、无当前视口 pin、无 staging 池 | 部分完成（CPU 侧视口 pin）：`TileCache::Entry` 增 `pins`，新增 `Pin/Unpin/PinnedBytes` 与 `MakeRoom`——淘汰从 LRU 尾往前找 `pins==0` 的受害者，全被 pin 时允许溢出（溢出上限即 pinned 工作集），`SetBudget` 仍无差别淘汰（宿主的预算声明高于 pin，保证契约的 `cpu_cache_bytes <= budget`）；`Source::GetTile` 增 `bool pin` 参数并在命中/插入后各 pin 一次，`Source::UnpinTiles` 一次性释放；`RenderView` 在 `collect()` 后、解码前构造全部 slot 的 key 表并装 RAII `PinGuard`，使先解出的瓦片在同组瓦片仍在解码时就被保护（覆盖解码与采样两段）。`decode_test` 新增六条断言（预算 `tile_bytes*8`、第 9 块触发淘汰、pinned 最老项存活、最老未 pin 项被淘汰、`Unpin` 归零但瓦片仍在、`SetBudget` 仍能压到 2 块以内）。未做：GPU 纹理 LRU（按方案 B 不落地，见下）、staging 池的真机收益量化。N-16 先把硬件路径的常驻对象池与两本账做了（§7.2.4，`IMAGELOADER_D3D12_POOL_MB` 默认 64 MiB），并把 NV12→RGBA 换成等价 Q32 定点（11.9 → 2.2 ms / 1024×576），再把这一步换算整体搬到 GPU 计算着色器（§7.2.6，4K 整块 60.1 → 47.6 ms，与 CPU Q32 逐字节相同）。**P1-4b 收口（双预算 + staging 池）已完成**：`pool::Ledger` 拆成 device 本（decoder/surface/command）与 staging 本（READBACK/UPLOAD 缓冲），各自上限 `IMAGELOADER_D3D12_POOL_MB` / `IMAGELOADER_D3D12_STAGING_MB`（默认各 64 MiB）、各自淘汰顺序、互不侵占；staging 复用加 2× 浪费上限，4K 回读不再被 1080p 请求占住；两本预算在 `CreateD3d12Backend` 就锁存并经 `GpuContext::NotePoolBudget` 上报，**无解码能力的机器也会打出** `d3d12 pool budgets: …`（960M 实测 `67108864 / 67108864`）。4K device 工作集因此从 60 MB 降到 27 MB。GPU 纹理 LRU 不落地：方案 B 已定「硬件瓦片不入缓存、允许重复解码」，瓦片解码完只借用回读、显存不留副本，要缓存纹理得先有一个跨请求的纹理键（现在没有），所以这一条不补 |
| P1-5 ✅ | `hardware_fallbacks` 恒 0、INFO 无后端列表 | 已完成（在现有契约字段内）：`SourceStats` 新增 `last_backend`（默认 CPU），取自 `BackendSet::LastBackend()`——即最近一次成功块解码实际服务的后端，`FillInstanceDesc` 的 `backend_active` 改用它，不再写死 `IVP_LOAD_BACKEND_CPU`；`hardware_fallbacks` 已由 `BackendSet::Fallbacks()` 统计（只有“非 CPU 后端声称支持却失败”才 +1）。能力位 `IVP_LOAD_CAP_HARDWARE_DECODE` 改为按实际注册推导（`BackendSet::HasKind(HARDWARE|GPU_COMPUTE)`），CPU-only 构建不再可能误报。前端首选了未注册的后端（如 `preferred_backend = HARDWARE`）时按 §7.1 降级到 CPU，**不**计入回退（那不是硬件失败），宿主通过 `backend_active == CPU` + 能力位缺失即可判断，`decode_test` 新增五条断言钉住这套语义。后端清单本身在 `IvpLoadInstanceDesc` 里没有字段，要逐后端名称/优先级需 SDK 追加（等 P1-2 引入硬件后端时一并提），本阶段不新造 opcode |
| P1-6 ✅ | 视口采样是纯标量逐像素路径：每个抽头一次 `unordered_map` 查瓦片、每通道一次格式解码、双线性 4 抽头且相邻像素重复查同一块，`imageloader_bench` 实测 ≈125 ns/px（1920×1080 一帧 250 ms，4× 缩小 1.67 s），与瓦片解码无关 | 已完成：`view_renderer.cpp` 把每层的已解码瓦片按块坐标摊成稀疏网格（`BuildGrid`/`CellAt`/`ReadCellPixel`），格式与可读性在摊平一次判定，抽头只剩索引 + 一次指针解引用；`SampleArea` 预先夹紧抽头区间（内部权重恒为 1.0，只有首末行/列算部分覆盖），行内用瓦片游标（跨块才重算 tx 与指针，不再每次除法查表）；面积与双线性都把 `1/65535` 提公因子（在 `acc/acc_a` 里约掉），每抽头少一次除法；双线性的水平两抽头共用同一行瓦片（`FetchRowPair`）；`RGBA8` 输出走直写快路径，跳过 `WriteRgba16` 的两次 switch。实测 `--size 4096 --views 6`：均值 377.9→215.7 ms（−43%），p50 252.6→151.4 ms，4× 缩小 627/633→344/350 ms，`tiles_decoded` 恒为 226、读盘字节不变（语义未动）；32768² 上 1:1 首屏 260→159 ms、4× 缩小 1.67 s→0.88 s。`decode_test` 新增两条钉住算术的用例（4×4 tiled 夹具整幅 AREA 均值 = 手算 40/50/30/255，1:1 双线性必须逐像素还原夹具，含跨块像素）。仍未做：整型定点累加；目标行并行已在 P1-9 落地 |
| P1-7 ✅ | 裸 `.265/.hevc` 单图未接入，HEVC CPU 后端只能由测试直接调用 | 已完成：把 SPS/PPS 解析从 DXVA 相关代码拆到始终编译的 `src/parser/hevc_headers.{h,cpp}`（`HevcSequenceParams`/`HevcPictureParams`、`ParseHevcSpsNal`/`ParseHevcPpsNal`/`FindHevcSps`），`src/parser/hevc_parser.*` 改为复用并继续只在 `IMAGELOADER_WITH_D3D12` 下编译；`src/format_hevc.{h,cpp}` 识别 Annex B 起始码，以 `IVP_LOAD_CONTAINER_UNKNOWN` + `IVP_LOAD_CODEC_HEVC`（`SINGLE_BLOCK | NO_RANDOM_ACCESS`、`tile_* = 0`）上报，`PROBE`/`OPEN` 只在 1 MiB 有界头里找 SPS，不为无解容器整文件读入；SPS 8 位报 `RGBA8`、>8 位报 `RGBA16`；`DecodeTile` 经 `BackendSet::CanDecodePixels(HEVC)` 预检（无解码器构建明确 `UNSUPPORTED`），整文件读入上限沿用 `kMaxSingleImageBytes`，像素数超 `max_tile_pixels` 返回 `OUT_OF_MEMORY`，由会话层映射为 `NEEDS_PRETILE`。测试：`decode_test` 新增 HEVC 全链路（`PROBE`/`OPEN`/`INFO`/`READ_TILE`/`READ_VIEW`、SPS-only 前缀只探不解、畸形 SPS 拒收），`IMAGELOADER_TEST_DATA_DIR` 注入测试目标；CPU-only 与 `-DIMAGELOADER_WITH_D3D12=ON` 两套构建 `ctest` 均全绿 |
| P1-8 ✅ | AVIF/HEIF 容器与 AV1 软件解码缺位 | 已完成：`src/format_isobmff.{h,cpp}` 解析 `ftyp`/`meta`/`hdlr`/`pitm`/`iinf`/`infe`/`iloc`/`iref`/`iprp`/`ipco`/`ipma`/`idat`/`mdat`，支持 AVIF/HEIF 非 grid 单帧、grid（cell 映射为 level tile，边缘按输出裁剪）、`auxl` alpha 合并、`hvcC`/`av1C`、`iloc` v0/v1；`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、序列/动图、非 alpha/缺失/重复辅助项、grid 载荷尾随字节与尺寸不匹配有界拒绝（分配前做 64 位溢出与文件边界校验）。`src/decode/decoder_dav1d.{h,cpp}` 接 dav1d 静态库（`scripts/build_dav1d.cmake`，pin `1.5.5`，`IMAGELOADER_WITH_DAV1D` 默认 ON），未找到时 AVIF 明确 `UNSUPPORTED`；未标注矩阵的 AV1 静图按 BT.601 解码。`source.cpp` 的 `ftyp` 分支接入 adapter；`PROBE`/`OPEN` 不解像素。测试：`tests/isobmff_test.cpp` 用 ffmpeg 生成的 `tests/data/avif_still.avif`、`avif_grid_alpha.avif` 与复用 `hevc_still.265` 构造的 HEIF 直图/grid 覆盖 probe/open/解码/alpha/边缘裁剪/畸形输入/像素预算；CPU-only 与 D3D12 两套构建 `ctest` 均全绿 |
| P1-9 ✅ | 视口采样只跑在调用线程：P1-6 之后 32768² 上 1:1 首屏仍 159 ms、4× 缩小 0.88 s，多核只用在瓦片解码，采样阶段整段串行 | 已完成：`RenderView` 把目标行切成互不重叠的行带（`kMinRowsPerBand = 16`，带数 `min(池线程数, out_height/16)`），经同一个 Session 工作池 `RunParallel` 并行，调用线程只在无池或只有一条带时内联，所以 `invoke` 仍不被采样独占。每个输出像素只在自己的 footprint 内取样、每条带只写自己那段 `dst`，像素与线程数、完成顺序无关（`decode_test` 新增「行带渲染与内联渲染逐字节一致」）。取消/取代按带记账：每条带记 `stopped_at`（第一条未采样的行），被取代时只清该带未采样的行——行带互不重叠，既不把 arena 旧内容当本帧，也不会误清别的带已渲染的行；`cancelled` 仍整体返回 `CANCELLED`。实测 32768²（8 视口、1920×1080 输出）：1:1 首屏 159→38.95 ms、2× 80.8/82.9 ms、4× 缩小 0.88 s→221/215 ms、均值 92.9 ms，`tiles_decoded`(1529)、命中率、读盘字节不变；8192² 同图 1:1 150.37→35.47 ms、4× 856/811→168.75/133.18 ms、均值 374.94→73.46 ms。两套构建（CPU-only 与 `-DIMAGELOADER_WITH_D3D12=ON`）编译无告警、`ctest` 均 4/4。仍可再做：整型定点累加、把行带调度与瓦片解码合成一次派发。逐视口明细与前后对照见 `docs/imageloader-performance.md` |

**P2（v0.3–v0.4 格式）**

| 编号 | 差距 | 落点 |
| --- | --- | --- |
| P2-1 ◐ | JPEG 2000/HTJ2K 缺位：`source.cpp` 原先直接返回不支持 | 已完成第一步（容器与分级探测）：`src/format_jpeg2000.*` 解析 JP2 box / 裸 codestream、`SIZ`/`COD` 与 SOT tile-part 索引，DWT 分辨率层映射成契约层（`RESOLUTION_LEVELS` + `footprint = 2^r`），`PROBE`/`OPEN` 不解像素。已完成第二步（OpenJPEG 像素）：`third_party/openjpeg`（v2.5.3 子模块）+ `src/decode/decoder_openjpeg.*` 以 CPU 后端注册，适配器拼“主头 + 该 tile 的 tile-part + `EOC`”迷你码流交给 `opj_get_decoded_tile`（`opj_decode` 按整幅 grid 返回，不可用于单 tile），按层设 `opj_set_decoded_resolution_factor`；`DecodeBlockRequest` 为此加 `resolution_reduction`/`tile_index`；16 位夹具与 ffmpeg `rgb48be` 逐通道比对（max ≤ 2）、level 0/3/6 尺寸与重复一致性已进 `ctest`（5/5）。已完成第三步（HTJ2K 像素）：`third_party/openjph`（`0.33.0` 子模块）+ `src/decode/decoder_openjph.*` 只声称 `IVP_LOAD_CODEC_HTJ2K`，因 OpenJPH 无 tile/ROI 选择，适配器改为“整层缩小图解码（`restrict_input_resolution`）+ 按 `(tx,ty)` 裁剪 + 同层缓存”，层像素/码流超预算返回 `OUT_OF_MEMORY` → 会话层 `NEEDS_PRETILE`；`j2k_ht.jph` 可逆夹具 12 tile 拼回整幅与源逐通道完全一致（容差 0），见 §7.3.4。已完成第四步（TIFF 内嵌 J2K/HTJ2K）：`LocateJpeg2000Payload` 在内存里按 box 长度定位 `jp2c` 并读 `SIZ`，`TiffAdapter::DecodeJpeg2000Tile` 把每个 TIFF tile 当单 tile 码流交给 OpenJPEG/OpenJPH（按 `Rsiz` 选后端），校验码流宽高与 TIFF tile 尺寸一致；`tiff_j2k.tif`（33005）12 个 tile 拼回整幅与源完全一致，`tiff_j2k_ycbcr.tif`（33003，样本本身是 RGB）按“标签 + photometric 一致才做 sYCC”的规则严格相等。已完成第五步（色彩/调色板/区域）：`colr`（enumCS 16/17/18）、`cdef`（Typ 1 alpha，Typ 2 拒绝）、`pclr`/`cmap`（单索引展开）解析进 `Jpeg2000Header` 并经 `DecodeBlockRequest` 透传，sYCC 按 T.800 附录 E 逆变换（`j2k_rgb16.jp2` 改标 enumCS 18 后与测试内独立算出的期望值逐通道差 0），视口裁剪走 `DecodeRegion` → `opj_set_decode_area`（全层窗口解码与整 tile 裁剪逐字节一致），最粗层 tile 不足 1 样本时改走整层解码 + 裁剪（`kWholeImageTile`）。剩余：ICC（method 2）、DICOM WSI 分片、JPEG XL。契约无需再改：`sdk-v1.4.0` 已给出 `IVP_LOAD_CONTAINER_JPEG2000 = 4`、`IVP_LOAD_CODEC_JPEG2000 = 11`、`HTJ2K = 12`、`IVP_LOAD_LEVEL_RESOLUTION_LEVELS = 0x4`、`IVP_LOAD_LEVEL_PREVIEW_AVAILABLE = 0x20`（旧文本称「4 空缺 / 11、12 空缺」已过时） |
| P2-2 ◐ | SVS/OME-TIFF/DICOM WSI 的层语义与内嵌 J2K | SVS/OME-TIFF 层语义已做（§13.2.2）：IFD 链页与 SubIFD 层分开计数、页数 > 1 置 `IVP_LOAD_SOURCE_MULTI_PAGE`；`ClassifyPages` 依 `ImageDescription` 识别 Aperio（`Aperio`/`|AppMag`）并丢弃 `label`/`macro`/`thumbnail` 页（最大页永不丢），识别 `<OME ` 并把同几何的 plane 页折叠为一层；普通多页 TIFF 不过滤。TIFF 内嵌 J2K/HTJ2K 像素已接（`format_tiff` 33004/33005/34712：每 tile 一份 JP2/JPH，`LocateJpeg2000Payload` 定位码流后按 `Rsiz` 路由后端；33003 已按 sYCC 解，仅当 photometric 声明 YCbCr 时生效）。DICOM WSI 分片已完成（§13.2.3）：`src/format_dicom.*` 解析 Part 10（显式/隐式 VR、文件元组取传输语法）、Image Pixel Module（`Rows`/`Columns`/`SamplesPerPixel`/`BitsAllocated`/`NumberOfFrames`/`TotalPixelMatrixColumns`/`Rows`）、`TILED_FULL`/`TILED_SPARSE`（`(5200,9230)` → `(0048,021E)/(0048,021F)` 反查坐标，缺帧补黑）与帧=瓦片映射；未压缩帧直读（`YBR_FULL`/`YBR_FULL_422` 解码时转 RGB），封装帧（JPEG baseline / JPEG 2000 / HTJ2K）走 `DecodeBlockRequest` 接缝并以 `tile_index = kWholeImageTile` 指定整帧；一文件=一层，容器报 `IVP_LOAD_CONTAINER_UNKNOWN`；`imageloader_dicom_test` 覆盖未压缩全铺/稀疏空洞/`YBR_FULL` 4:4:4 与 `YBR_FULL_422` 4:2:2 逐像素/HTJ2K 逐像素/JP2 几何与九类拒绝。仍缺：多文件层聚合、Aperio `MPP`/OME `PhysicalSizeX`/DICOM `PixelSpacing` 的物理尺度（需先给 SDK 加字段）、真正的通道合并 |
| P2-3 ✅ | stripped TIFF 无自建内存金字塔 | 已完成：`format_tiff.cpp` 为单 IFD、非 tiled、`tiles_x = 1` 的行带文件追加 1/2、1/4、1/8 三级内存层（`kSyntheticMaxShift = 3`、`kSyntheticMinDimension = 256`、`kSyntheticStripBudget = 64 MiB`），层几何取「整幅宽 × (行带高 >> shift)」，`DecodeSyntheticTile` 按输出行带定位源行带、逐条走源级 `DecodeTile` 并做 `2^shift × 2^shift` 盒式均值，右/下边缘按实际覆盖缩小除数；合成层不带 `IVP_LOAD_LEVEL_NATIVE_PYRAMID`/`IVP_LOAD_SOURCE_NATIVE_PYRAMID`，`EnsureTileIndex` 直接成功、`GetTileLocation` 明确报无文件位置，tiled/planar/行带超预算/小图不生成。测试：`decode_test` 用 1027×1027（strip 16 行、奇数边）验证级数 3、半级/四级几何与 `tiles_y`、半级与边缘块等于 2×2 盒式均值（容差 1）、四级等于 4×4 均值、越界瓦片拒绝，以及 `READ_VIEW` 四分之一视口落到 level 2；tiled 1024² 与 128² 仍单层。详见 §13.2.1 |
| P2-4 ◐ | JPEG XL/AVIF/HEIF 与 `NEEDS_PRETILE` 路径（WebP 已移出范围） | AVIF/HEIF 与 dav1d 已完成（P1-8）；JPEG XL 容器与 SizeHeader 探测已完成（`format_jpegxl.*`，`PROBE` 不解 group，`jxlp` 按序号拼接，无 libjxl 后端时 `UNSUPPORTED`）；JPEG XL 像素已接（`src/decode/decoder_libjxl.*`，位流 LSB 优先、整帧解码后按视口裁剪、超预算 `NEEDS_PRETILE`）；JPEG XL 的 DC 层（1/8）已接（两层、`PlanView` 在 1/8 以下选 DC 且单块细层不混合，见 §13.4 第三步，实测不省解码时间、省的是缓存与采样）。**WebP 已移出支持范围**：画布上限 16383×16383、无 tile/无金字塔/无分辨率层，只可能是整帧降级，`source.cpp` 不再有 RIFF/`WEBP` 分支（`.webp` 按无法识别的容器拒绝），libwebp 子模块登记与 CMake 选项一并删除，SDK 的 `IVP_LOAD_CONTAINER_WEBP`/`IVP_LOAD_CODEC_WEBP` 常量保留但不实现。AVIF/HEIF 的 `thmb` 缩略项已当预览层接入（level 1、`NO_RANDOM_ACCESS | PREVIEW_AVAILABLE`、源标志 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`；解不出/不小于主图/宽高比偏差超 2% 就跳过，见 §13.5）。剩余：JPEG XL 的预览帧（`PreviewHeader`/`JXL_DEC_PREVIEW_IMAGE`）、ImageMetadata 位深/alpha 字段 |
| P2-5 ✅ | TIFF Deflate 只有接缝、没有可靠 zlib：Windows 不带 zlib，`IMAGELOADER_HAVE_ZLIB` 恒关，压缩标签 8/32946 的 tile 一律报不支持 | 已完成：`third_party/zlib`（pin `v1.3.1`，上游 `madler/zlib`，不 fork）静态编入，CMake 先 `find_package(ZLIB)`，找不到且 `IMAGELOADER_BUNDLED_ZLIB=ON` 时由顶层 CMake 建 `imageloader_zlib` 静态目标直接编译 zlib 的 C 源（不 `add_subdirectory`：zlib 自己的 CMakeLists 会把子模块里被跟踪的 `zconf.h` 改名成 `zconf.h.included` 并生成一份新的，等于永久弄脏第三方目录），同时 `add_library(ZLIB::ZLIB ALIAS ...)` 并把 `ZLIB_INCLUDE_DIR`/`ZLIB_LIBRARY` 写回 cache（否则 libjxl 的嵌套 brotli 会自己再探测一次并把 NOTFOUND 缓存住）；`decoder_tiff_codecs.cpp::DecodeDeflate` 用 `inflateInit/inflate` 有界解压到 `expected_limit + 1`，截断流/超预算/短输出三种都明确报错。测试：`decode_test` 的 `MakeDeflateTiff`/`MakeTruncatedDeflateTiff` 在 `IMAGELOADER_HAVE_ZLIB` 下跑（四块 zlib 流拼回渐变并逐像素校验、截断流返回 `PLUGIN_ERROR`），无 zlib 构建时那条断言改成 `UNSUPPORTED`。详见 §13.2 |

**P3（发布与文档）**：`package_imageloader_plugin` 打包目标与 LICENSE 汇总；`shaders/` 随 P1-2 落地；许可门禁策略未定，先不照抄 imagegl-plugin 的 licchk 流程。

### 18.3 建议的提交切分

按「一次提交一件事」拆：`feat(threads): add decode worker pool and async prefetch queue` → `feat(view): drop stale view generations` → `feat(render): blend adjacent levels while zooming` → `perf(bench): add the 32K tiled BigTIFF viewport benchmark` → `test(tiff): cover index limits and sub-IFD cycles` → `refactor(decode): introduce the decode backend interface` → `feat(d3d12): probe the D3D12 video decoder profiles` → `feat(d3d12): decode HEVC/AV1 on the D3D12 video queue and drop D3D11` → `feat(stats): count real hardware decodes and pin the GPU accounting story` → `fix(nv12): convert I420/709 like the software path instead of the 601 table` → `perf(view): sample the viewport on disjoint row bands` → `feat(jpeg2000): probe JP2 codestreams and map DWT levels` → `feat(openjpeg): decode JPEG 2000 tiles through OpenJPEG` → `feat(htj2k): decode HTJ2K tiles through OpenJPH` → `feat(tiff): decode embedded JPEG 2000 tiles` → `feat(jpegxl): decode JPEG XL through libjxl`。每步单独验证 `ctest` 通过并同步本节状态。

