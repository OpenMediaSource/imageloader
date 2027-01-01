# ImageLoaderPlugin

ImageViewer 的**十亿像素级大图硬件加速解码与视口采样传输插件**。它以**进程外插件**的形式工作：宿主在独立沙箱进程中加载 `imageloader_plugin.dll`，完成 `HELLO` 握手后按视口请求图像；插件负责容器探测、金字塔索引、硬件优先的分块解码、视口选层采样与缩放，并只把目标显示尺寸的视口像素传回宿主。

插件实现 [ImagePluginSDK](https://github.com/OpenMediaSource/image-plugin-sdk) 定义的契约，不是自己的一套私有接口；本仓库不携带任何契约声明的副本，只按 SDK 的 `include/` 编译。与 `imagegl-plugin`（GPU 增强算子）同构：独立仓库、独立 pin 的 SDK 子模块、由 `ivplugin-host` 沙箱加载、只导出 `ivPluginGetApiV1` 一个符号。

## 要解决的问题

现有 `Image::ImRead` 走「整个文件解码进一块 `Mat`」的路径，代价随像素数线性上升：

| 图像尺寸 | 像素数 | RGBA8 常驻 | 实际可行性 |
| --- | --- | --- | --- |
| 8000 × 6000 | 0.48 亿 | 0.19 GB | 常规路径可接受 |
| 16384 × 16384 | 2.7 亿 | 1.07 GB | 已接近 32 位进程与桌面内存的舒适区上限 |
| 32768 × 32768 | 10.7 亿 | 4.29 GB | 整幅解码不可行 |
| 100000 × 100000 | 100 亿 | 40 GB | 必须换模型 |

十亿像素的关键不是「解码更快」，而是**不解码用不到的部分，也不传输用不到的像素**：

- 概览时只从合适的金字塔层取视口覆盖的瓦片，在插件内采样缩放成 4K 视口（约 800 万像素、RGBA8 约 33 MB），与整幅相差三个数量级。
- 放大时只采样当前视口对应的源像素，不读取整个高分辨率层；需要 1:1 像素时可交给宿主或 `imagegl-plugin` 再做显示放大/增强。
- 对常见分块格式优先走硬件解码（Windows 首版只用 D3D12 Video；D3D 无 JPEG profile，故 JPEG 暂由 CPU 兜底），不可用时逐块自动回退 CPU。

因此插件以「数据源 + 金字塔 + 瓦片 + 解码后端 + 视口渲染」为一等公民：解码按块发生、纹理按块缓存、视口按显示尺寸输出。

## 能力边界

负责：

- 容器探测：只读文件头与索引，给出层数、每层尺寸、瓦片网格、codec/profile，不解码像素
- 数据源打开与索引：按需解析 IFD / 目录，建立瓦片偏移表，不整幅读入
- 硬件优先解码：按 codec/profile/尺寸选择硬件固定功能、GPU Compute 或 CPU 后端；单块失败自动回退，Windows 首版为 D3D12 Video（设备、逐块能力判定与真实提交都已就位；D3D 无 JPEG profile，实际可覆盖的是 HEVC/AV1），可选 NVDEC/NVJPEG
- 视口采样与缩放：`READ_VIEW` 根据源视口与目标显示尺寸选择金字塔层、计算覆盖瓦片与滤波边缘、在 GPU 内采样/缩放/转换色彩与格式，只返回一张目标尺寸视口图
- 放大视口采样：缩放比 > 1 时只取当前视口源像素；支持 `NATIVE_CROP` 返回 1:1 像素，便于宿主或 `imagegl-plugin` 做显示放大或超分
- 瓦片缓存：GPU 解码纹理 LRU 与 CPU 回读/瓦片 LRU，分别按显存与内存预算计费，命中不走解码
- 传输优化：支持 `IVP_BUFFER_FLAG_QUERY_SIZE` 两段式分配、大输出共享内存零拷贝
- 并行、预取与取消：多瓦片并行解码、视口方向预取、`IvpPluginApi::cancel` 与 `view_id` 代次取消；GPU 设备丢失可降级 CPU

不负责：

- UI 手势、窗口管理、显示合成（ImageViewer App 侧）
- 超分、降噪、锐化、色调映射等增强算子（`imagegl-plugin`）
- 普通小图格式的日常读写（`ImageViewLib` 的 `ImRead` / `ImWrite` 已覆盖）

## 契约落位

SDK 的 9 个标准 opcode 语义都是「已有整幅缓冲，做一次变换」，没有「按坐标从数据源取一块」或「按视口采样合成」的语义；用 `IVP_OP_SCALE` 一类去承载加载会把缓冲约定搅混。加载能力因此放在 **vendor 空间**，不新增导出符号、不改 `IVP_PLUGIN_ABI_VERSION`：

| opcode | 名称 | 作用 | buffer 约定 |
| --- | --- | --- | --- |
| `IVP_OP_VENDOR_BASE + 1` | `IVP_LOAD_PROBE` | 只读头部/索引，返回层、瓦片与 codec 描述 | `[0]` 输出：描述结构 |
| `+ 2` | `IVP_LOAD_OPEN` | 打开数据源，返回实例内句柄与后端状态 | `[0]` 输出：描述结构 |
| `+ 3` | `IVP_LOAD_INFO` | 查询句柄能力、硬件后端、统计与缓存状态 | `[0]` 输出：描述结构 |
| `+ 4` | `IVP_LOAD_READ_TILE` | 解码一块原始瓦片（测试/回退用） | `[0]` 输出：像素（可 `QUERY_SIZE`）|
| `+ 5` | `IVP_LOAD_PREFETCH` | 预取提示，不返回像素 | 无 |
| `+ 6` | `IVP_LOAD_CLOSE` | 释放句柄、GPU 资源与缓存 | 无 |
| `+ 7` | `IVP_LOAD_READ_VIEW` | 选层、采样、缩放并返回单张目标尺寸视口图 | config 请求；`[0]` 像素，`[1]` 可选元数据 |
| `+ 8` | `IVP_LOAD_SET_BUDGET` | 调整在途句柄的 CPU/GPU 预算（缩小时立即按 LRU 淘汰） | 无 |

要点：

- 契约本身由 SDK 发布：`third_party/image-plugin-sdk/include/imageloader/loader_contract.h`（`IVP_LOAD_CONTRACT_VERSION` 4——契约 4 把 `IvpLoadViewInfo` 原先的空闲 dword 定成 `decode_us`，结构体大小不变）。本仓库不再持有契约头，`src/` 直接 `#include "imageloader/loader_contract.h"` 编译 SDK 的那一份，宿主侧读同一个文件，不存在两份编号。
- `IVP_CAP_BIT(op)` 是 `1u << (op - 1)`，vendor opcode 落在 `0x10000` 之后无法用该宏表达能力位，所以握手时只置 `IVP_CAP_VENDOR`，具体支持的 vendor op 由 `IVP_LOAD_INFO` 的 `contract_version` 与能力位回报。
- 配置块走 `IVP_CONFIG_VENDOR_BASE + n`，结构体全部 POD 且带 `struct_size`，字段只追加。`READ_VIEW` 使用 `IVP_CONFIG_VENDOR_BASE + 7`（`contract_version` 2 引入），`SET_BUDGET` 用 `+ 8` 并带 `IVP_LOAD_CAP_HOST_BUDGET`（`contract_version` 3 引入）。
- 内存预算由宿主下发：`OPEN` 可选携带 `IvpLoadOpenRequest`（缓存就在 `OPEN` 里构造），运行期用 `SET_BUDGET` 调整；过小的值抬到插件下限（32 MiB）并由 `INFO` 回真实值，某侧为 0 表示该侧不变。`INFO` 另报 `cpu_peak_bytes`/`gpu_peak_bytes`。
- `READ_VIEW` 请求携带源图视口、目标显示尺寸、旋转/翻转、滤波与质量档、输出格式、`view_id` 等；输出为最终显示尺寸像素，推荐走 shared arena，元数据回报实际层、是否部分结果/硬件回退/放大裁剪等。
- `READ_TILE` 保留为底层原始瓦片接口，正常查看使用 `READ_VIEW`，避免宿主传输源分辨率瓦片后再缩放。

## 硬件解码与格式

Windows 首版优先；后端选择按运行期探测，任何硬件失败都可逐块回退 CPU。解码已收在 `IDecodeBackend` 接缝后面（`decoder_backend.h` / `backend_select.*` / `decoder_cpu.*`）：格式适配器只定位压缩块，后端负责解出字节流或像素，`BackendSet` 按首选后端排序并逐候选尝试、失败计回退，CPU 恒为最后兜底。硬件后端只有一条：D3D12 Video（`gpu_context.*` / `decoder_d3d12.*`，构建开关 `IMAGELOADER_WITH_D3D12`，默认关；D3D11 路径已按“只用 D3D12”的口径物理删除）。它建自己的无界面 `ID3D12Device` 与 `ID3D12VideoDevice`、按驱动的真实 profile 逐块问 `D3D12_FEATURE_VIDEO_DECODE_SUPPORT`，设备不可用或驱动不支持时整条路径退回 CPU 且不误报能力；提交侧走 decoder/heap/视频命令列表/围栏，回读按 plane 拷 NV12 再在 CPU 转 RGBA。实测 D3D11/D3D12/DXVA 都没有 JPEG decoder profile，所以 **JPEG 目前恒走 CPU**；输出面是 NV12，因此 10/12-bit 与 4:2:2/4:4:4 的 HEVC 流由后端明确拒绝并回落 CPU（驱动本身不报错，会把它们解进 NV12 交回错图，详见 `docs/design.md` §7.2.2）；HEVC/AV1 是否声称由两个 per-codec 开关决定，默认都不声称（细节见下文状态一节）。

HEVC 的位流解析与解码管线（`src/parser/` 下的 `bit_reader.*` / `hevc_parser.*` + 真实的 `CreateVideoDecoder`/`DecodeFrame`）已写完并在测试机上用 ffmpeg 生成的静帧逐字段核对过。D3D11 时代的老结论（Intel HD 530 接受提交却输出全 0、Intel UHD Graphics 630 的 `SubmitDecoderBuffers` 直接 `0x80070057`）在 D3D12 上不再成立：UHD 630 的 `ID3D12VideoDevice` 可用（1 个 profile：HEVC Main，1920×1080 的 `DecodeSupport` 为可解、tier 2），256×144 HEVC Main 静帧提交返回 `status 0` 并解出与 libde265 一致的画面（Y 均值 117.70 对 117.91、整幅 `mean |delta|` 6.07）。是否对 HEVC 声称支持仍收在 `IMAGELOADER_D3D12_DECODE_HEVC` 之后、**默认不声称**：上面那 6.07 已在 N-11e 查清为 NV12→RGBA 误用 BT.601 整数表（修完与软件路径逐字节一致），并在 UHD 630 上复跑确认两个几何均为 `mean |delta| 0`（见 `docs/design.md` §7.2.5）；开关仍关，是因为覆盖面只有一台机器、一种 profile、两个小几何，缺大分辨率/10 bit/多 slice 的验证。AV1 的硬件路径已补到位流解析（`src/parser/av1_parser.*`，单测 `imageloader_av1_test`）与 `DXVA_PicParams_AV1`/`DXVA_Tile_AV1` 提交（`src/decode/av1_dxva.*`），只支持 Profile 0 / 8-bit / 4:2:0，同样收在 `IMAGELOADER_D3D12_DECODE_AV1` 之后默认不声称——本机没有支持 AV1 解码的适配器（`HasProfile(AV1)=0`），没有可验证的硬件。AV1 的软件解码已由 dav1d 提供，见下。细节见 `docs/design.md` §7.2.2。

HEVC 的可解码性不依赖硬件：软件后端 `src/decode/decoder_hevc_cpu.*` 用 libde265（子模块 `third_party/libde265`，钉 `v1.1.3`，构建选项 `IMAGELOADER_WITH_LIBDE265` 默认 ON）以 `IVP_LOAD_BACKEND_CPU` 注册在硬件之后，硬件不声称或失败时由它解码，`hardware_fallbacks` 不因软解而增加。它与 ffmpeg 的重建逐通道偏差平均 0.18、最大 1（`imageloader_hevc_test`）。裸 `.265/.hevc`（Annex B）单图已接入：`PROBE`/`OPEN` 在有界头里读 SPS（不整文件读取、不解像素），整块解码经后端接缝。AV1 的 CPU 后端 `src/decode/decoder_dav1d.*` 消费静态 dav1d（子模块 `third_party/dav1d`，钉 `1.5.5`，构建选项 `IMAGELOADER_WITH_DAV1D` 默认 ON，库由 `scripts/build_dav1d.cmake` 构建到 `build-dav1d/prefix` 或用 `-DDAV1D_ROOT=...` 指定）。HEIF/AVIF 容器已接入：`PROBE`/`OPEN` 只解析 ISOBMFF 头、item 表与 grid/alpha 关系，不解像素；grid 每个 cell 按 level tile 映射，非 grid 整帧受预算约束；`auxl` alpha 与主图合并；`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、序列/动图与非 alpha 辅助项明确返回不支持，`thmb` 缩略项已当预览层接入（level 1，缩小视口选它；不可解、不小于主图或宽高比与主图相差超过 2% 就跳过）。AVIF/HEIF 测试为 `imageloader_isobmff_test`，见 §7.3.1、§7.3.2 与 §13.5。

| 格式/codec | 解码路径 | 随机访问与大图策略 | 阶段 |
| --- | --- | --- | --- |
| 未压缩 / Deflate / LZW / PackBits | 直接视图、zlib（系统库或 `third_party/zlib` 子模块）、自研 LZW/PackBits | BigTIFF 按 tile 直接访问 | v0.1 / v0.2 |
| JPEG baseline | CPU（stb/libjpeg-turbo）；D3D 无 JPEG profile，硬件路线只剩 oneVPL 直连或自研 compute shader（未立项） | BigTIFF tile；受 surface/profile 上限约束 | v0.2 |
| JPEG progressive | CPU libjpeg-turbo | BigTIFF tile | v0.2 |
| JPEG 2000 | CPU OpenJPEG（已接） | codestream tile + DWT 分辨率层局部解码；后续评估 GPU Compute | v0.3 |
| HTJ2K | CPU OpenJPH（已接，整层解码 + 裁剪） | OpenJPH 无 tile/ROI 选择，按分辨率层整层解码后裁剪 tile；层超预算返回 `NEEDS_PRETILE` | v0.3 |
| TIFF 内嵌 J2K/HTJ2K（33003/33004/33005/34712） | CPU OpenJPEG / OpenJPH（已接） | 每个 TIFF tile 是一份完整 JP2/JPH，`LocateJpeg2000Payload` 定位 `jp2c` 后按 `Rsiz` 选后端；`33003`（Aperio sYCC）在压缩标签与 `PhotometricInterpretation = 6` 同时成立时按 sYCC 逆变换 | v0.3 |
| JPEG XL | CPU libjxl（已接，整帧解码 + 裁剪）：容器探针 + 像素 + DC 层都通了，两层（全分辨率、DC 1/8） | 公共 API 无精确 ROI；整帧在预算内解码后按视口裁剪，超预算返回 `NEEDS_PRETILE`；DC 层省缓存与采样，不省解码时间（libjxl 只能 flush 到整帧缓冲）；预览帧与内存金字塔列 v0.5 | v0.4 |
| AVIF/HEIF grid | dav1d（AV1，已接）/ HEVC CPU libde265（已接）+ 可选 D3D 硬件（默认不声称） | 每个 grid cell 是独立帧，按 cell 解码与合成；alpha 经 `auxl` 合并 | v0.4 |
| AVIF/HEIF 非 grid | 同上 | 整帧预算内缓存；超预算返回 `NEEDS_PRETILE`；有 `thmb` 时缩小视口走预览层 | v0.4 |
| 裸 HEVC 单图（`.265/.hevc`） | CPU libde265（已接）+ 可选 D3D 硬件（实验） | 无随机访问；整帧预算内解码，超预算返回 `NEEDS_PRETILE`（见设计文档 6.3） | 降级路径 |
| DICOM WSI（Part 10，TILED_FULL/TILED_SPARSE） | 未压缩 / 封装 JPEG baseline / JPEG 2000 / HTJ2K（复用既有后端） | 一个文件算一层，帧按共享/逐帧位置映射成瓦片；无原生金字塔，多文件金字塔留后续 | v0.4 |
| JPEG / PNG | CPU | 无原生分块，受限降级（见设计文档 6.3） | 降级路径 |

BigTIFF 解析 IFD/SubIFD、tile 索引、Predictor/Planar/JPEGTables 等；JPEG 2000 按 decode area + resolution factor 只解视口相关 tile。JPEG XL 与非 grid AVIF/HEIF 没有可用的通用 ROI：插件不会每帧静默整帧解码，超预算时用 `APPROXIMATE`（DRAFT）或 `NEEDS_PRETILE`（NORMAL/HIGH）明确回报；group-selective 与离线预瓦片列在 v0.5 评估。HEVC 专利许可策略需在发布前单独确认。

硬件解码得到的 GPU surface（NV12/P010/YUV 等）在插件 GPU shader 内完成色彩/格式转换、视口采样与合成；只对最终视口做一次回读并写入共享内存。GPU 纹理不跨进程共享，跨进程只传最终视口图像。

## 视口查看体验

- **缩小时**：选择满足目标分辨率的最小金字塔层，只解码视口覆盖的瓦片；插件内做抗混叠采样后按目标尺寸传输，避免下载高分辨率瓦片。
- **放大时**：主层取 level 0，只采样当前视口源像素；默认可上采样到显示尺寸，或用 `NATIVE_CROP` 返回 1:1 源像素交给宿主/`imagegl-plugin` 放大与增强。
- **平移/缩放交互**：手势中可先用 `DRAFT` 低层/轻量采样快速出图，稳定后细化；`view_id` 递增取消过期请求，保留已解码瓦片，预取相邻瓦片与下一层。`DRAFT` 允许比比例规则再粗一层（放大倍数 ≤ 2）、置 `APPROXIMATE`；若它正好与 `NORMAL` 同层且 1:1，不置位，宿主不必为同一帧再问一次。
- **无金字塔输入**：`DRAFT` 有界稀疏采样；`NORMAL/HIGH` 在预算内全量覆盖，否则明确提示需要金字塔，不静默整幅解码。

细节（`READ_VIEW` 结构体与枚举、选层与采样管线、BigTIFF/JPEG 2000/JPEG XL/AVIF/HEIF 解码方案、硬件后端矩阵与回退、缓存/显存预算、线程与取消、错误与安全、性能目标、开放问题与分期）见 [`docs/design.md`](docs/design.md)。

## 状态

**v0.1 CPU 加载与视口路径已实现。** 仓库可编译插件库与无界面测试：

- `imageloader_plugin`（Windows `imageloader_plugin.dll` / Linux `libimageloader_plugin.so`）按 SDK 契约导出唯一符号 `ivPluginGetApiV1`，握手里置 `IVP_CAP_VENDOR`，`IVP_PLUGIN_ABI_VERSION` 保持 1。
- `PROBE` / `OPEN` / `INFO` / `READ_TILE` / `PREFETCH` / `CLOSE` / `READ_VIEW` 已接入真实数据源、句柄表、取消记录和瓦片缓存。
- TIFF/BigTIFF 支持 tiled/stripped、未压缩/PackBits/LZW/Deflate（zlib 在构建时可用即生效：系统 zlib 优先，否则编 `third_party/zlib` 子模块）、水平预测器、Planar 1/2、调色板与 JPEG-compressed tile（含 `JPEGTables`）；JPEG/PNG 单块 `PROBE`/`OPEN` 只解析头部（PNG `tRNS` 正确报告 alpha），解码延迟到 `READ_TILE`/`READ_VIEW`。
- stripped TIFF（单 IFD、非 tiled、行带访问）在解析后自建内存金字塔：追加 1/2、1/4、1/8 三级，层几何为「整幅宽 × (行带高 >> shift)」，`DecodeSyntheticTile` 按输出行带回源解码对应行带并做 `2^shift × 2^shift` 盒式均值（边缘按实际覆盖缩小除数），所以缩小视图不再整幅解 level 0；合成层不冒充文件层（不带 `IVP_LOAD_LEVEL_NATIVE_PYRAMID`/`IVP_LOAD_SOURCE_NATIVE_PYRAMID`），tiled、planar、单条行带超 64 MiB 或最小边不足 256 像素时不生成。详见 `docs/design.md` §13.2.1。
- 多页 TIFF 的页语义：IFD 链上的目录是一页、SubIFD 是同一页的缩小层，页数 > 1 报 `IVP_LOAD_SOURCE_MULTI_PAGE`；Aperio SVS 的 `label`/`macro`/`thumbnail` 页（按 `ImageDescription` 识别）不进层表，OME-TIFF 同几何的 plane 页折叠为一层，普通多页 TIFF 不过滤。详见 `docs/design.md` §13.2.2。
- 裸 HEVC（`.265/.hevc`，Annex B）单图：`PROBE`/`OPEN` 只在 1 MiB 有界前缀里读 SPS、报告单块/无随机访问，`READ_TILE`/`READ_VIEW` 整块经 `BackendSet::DecodePixels(HEVC)` 解码；SPS/PPS 解析在无 DXVA 依赖的 `src/parser/hevc_headers.*`（始终编译），`src/parser/hevc_parser.*` 仅随 D3D12 构建；畸形 SPS 拒绝，无切片前缀可探测/打开但解码报错。
- AVIF/HEIF：`format_isobmff.*` 解析 `ftyp`/`meta`/`iinf`/`iloc`/`iref`/`iprp`/`idat`/`mdat`，支持 grid 与非 grid 静图、`hvcC`/`av1C`、`auxl` alpha 合并、`thmb` 缩略预览层（level 1，源标志 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`）；AV1 走 dav1d CPU 后端，HEVC 走 libde265 CPU 后端；`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、序列/动图和非 alpha 辅助项明确返回不支持；所有 box 偏移/长度在分配前做 64 位溢出与文件边界校验。
- JPEG 2000：`format_jpeg2000.*` 识别 JP2 容器（`jP  ` 签名 + `jp2c` 定位，`ftyp` brand 含 `jph ` 即 HTJ2K）与裸 codestream（`SOC`/`SIZ`），解析 `SIZ`/`COD`（参考网格、tile 尺寸、分量位深与子采样、分解级数、progression、5/3 与 9/7）并建 SOT tile-part 索引（`Psot`，为 0 时按 bit-stuffing 规则前扫 `FF90`/`FFD9`）；每个 tile-part 只读 12 字节，`PROBE`/`OPEN` 从不触碰 packet 数据。DWT 分辨率层直接映射为契约层（第 r 层尺寸与 tile 按 `2^r` 同比减半、`footprint = 2^r`、`RESOLUTION_LEVELS`，`NATIVE_PYRAMID | PREVIEW_AVAILABLE`）。
- JPEG 2000 像素由 `src/decode/decoder_openjpeg.*` 解（子模块 `third_party/openjpeg`，钉 `v2.5.3`，构建选项 `IMAGELOADER_WITH_OPENJPEG` 默认 ON）：适配器把“主头 + 该 tile 的 tile-part + `EOC`”拼成迷你码流交给 `opj_get_decoded_tile`（`opj_decode` 会按整幅 grid 返回，不能用于单 tile），并按层设 `opj_set_decoded_resolution_factor` 直接解出缩小图；分量 1/2/3/4 映射灰度/灰度+alpha/RGB/RGBA，子采样按比例上采样，>8 位输出 `RGBA16`。色彩按 `colr` 处理（enumCS 16/17/18 → sRGB/灰度/sYCC，sYCC 走 T.800 附录 E 逆矩阵），`cdef` 指定 alpha 分量，`pclr`/`cmap` 展开索引调色板；`DecodeRegion` 把视口窗口交给 `opj_set_decode_area`，最粗层 tile 不足 2 像素时改走整层解码后裁剪。子模块缺失或无后端时 `DecodeTile` 明确返回 `UNSUPPORTED`，不返回假数据。HTJ2K（`jph `）像素路径已接入 OpenJPH。
- HTJ2K 像素由 `src/decode/decoder_openjph.*` 解（子模块 `third_party/openjph`，钉 `0.33.0`，构建选项 `IMAGELOADER_WITH_OPENJPH` 默认 ON）：OpenJPH 的公共 API 只能整条码流解码并按 `restrict_input_resolution` 降分辨率，**没有 tile/ROI 选择**（单 tile 迷你码流会被它判为码流不完整），所以适配器按 `(level, format)` 缓存“该分辨率层的整幅缩小图”，同层各 tile 直接从缓存裁剪；层像素数超 `max_pixels`（默认 64 M）或码流超 512 MiB 时返回 `OUT_OF_MEMORY`，会话层映射成 `NEEDS_PRETILE`。分量 1/2/3/4、位深 ≤16、4:4:4 有明确支持面，非 4:4:4 明确报不支持。
- TIFF 内嵌 J2K/HTJ2K（`Compression` 33003/33004/33005/34712）由同一对后端解：WSI 风格 TIFF 的每个 tile 存的是一份**完整 JP2 文件**，`LocateJpeg2000Payload` 在内存里按 box 长度跳过 `ftyp`/`jp2h` 等、定位 `jp2c` 负载，再从 `SIZ Rsiz` 判断是否 HT，交给对应后端（`tile_index = 0`、无层降采样，因为每块就是一条单 tile 码流）；码流声明的宽高必须与 TIFF 的 tile 尺寸一致。Aperio `33003` 的 tile 存 sYCC，只有压缩标签与 `PhotometricInterpretation = 6` 同时成立才做 sYCC→RGB，否则按 RGB 解。
- DICOM WSI：`format_dicom.*` 认 128 字节 preamble + `DICM`（`Source::Open` 的头部探针随之从 16 字节扩到 132 字节），按显式/隐式 VR 读文件元组取 `(0002,0010)` 传输语法，支持 `1.2.840.10008.1.2`（隐式 LE）、`.1.2.1`（显式 LE）、`.4.50`（JPEG baseline）、`.4.90/.4.91`（JPEG 2000）与 `.4.201/.4.202/.4.203`（HTJ2K），其余带 UID 明确拒绝（BE、Deflated、RLE、JPEG lossless/extended、JPEG-LS、多分量）。**一个 DICOM 文件算一层**（金字塔每层一个文件，契约 `OPEN` 单路径无法聚合多文件），帧按 `(5200,9230)` → `(0048,021A)` → `(0048,021E)/(0048,021F)` 的共享/逐帧位置映射成瓦片：`TILED_FULL` 按行主序直映射，`TILED_SPARSE` 反查 tile 坐标、缺帧空洞在 `READ_TILE` 补全 0。未压缩帧按 `Rows/Columns/SamplesPerPixel/BitsAllocated` 直读（8 位展宽 `×257` 到 16 位通道，16 位左对齐直通），光度解释 `MONOCHROME2`/`RGB` 直读，`YBR_FULL`（4:4:4）与 `YBR_FULL_422`（4:2:2，`Y1 Y2 Cb Cr` 每两个像素共享一组色度）在解码时按全范围 BT.601 转成 RGB，`YBR_RCT`/`YBR_ICT` 只认封装帧（那是码流自己的变换）；封装帧复用 `DecodeBlockRequest` 接缝走 J2K/HTJ2K 后端，一帧就是整幅图所以用 `kWholeImageTile`（不是 TIFF 的 `tile_index=0`），边缘瓦片按真实尺寸裁剪。容器报 `IVP_LOAD_CONTAINER_UNKNOWN`（契约无 DICOM 常量，与裸 HEVC 同先例），不置任何 source/level flag，单文件不冒充原生金字塔。详见 `docs/design.md` §13.2.3。
- `READ_VIEW` 支持选层、源裁剪、最近邻/双线性/AREA 采样、旋转/翻转、`NATIVE_CROP`、`ALLOW_UPSCALE`、`OUT_OF_BOUNDS`、可选元数据与 `NO_CACHE`；AREA 对越界采样按透明黑计权，混合使用预乘 alpha，`DRAFT` 报告 `APPROXIMATE`。
- 视口缩放落在两层之间时，按 `log2(footprint)` 权重混合相邻层并置 `IVP_LOAD_INFO_LOD_BLEND`（`NEAREST`/`DRAFT` 不混合），避免出现放大过的粗层。
- `READ_TILE` 与 `READ_VIEW` 输出各有默认 256 MiB 负载预算；`PREFETCH` 只把 `(level,tx,ty)` 列表排进会话工作池并立即返回（`deferred`），按 CPU 预算的 1/4（下限 8 MiB）估算截断，超过预算的尾部直接丢弃，`CLOSE` 会等该句柄的在途预取结束再释放文件。
- 每个会话持有一个工作池（`clamp(hw-1,1,8)` 个线程）：`READ_VIEW` 的缺块并行解码，主线程按瓦片坐标聚合；采样阶段再按目标行带（互不重叠，每带只写自己那段输出）投回同一个池，输出与线程数无关；同一瓦片被重复请求时可能被解两次，结果一致。
- CPU 缓存预算可由宿主下发：`OPEN` 带 `IvpLoadOpenRequest` 或运行期 `SET_BUDGET`，低于 32 MiB 抬到下限，`INFO` 回真实值与峰值；预取队列按 `预算/4` 派生（下限 8 MiB），缩预算时立即按 LRU 淘汰，未下发时仍是默认 512 MiB。
- `READ_VIEW` 的 `view_id` 按宿主手势代次比较（单调，0 视为未指定）：新代次一到，旧请求丢块并带 `PARTIAL` 返回，排队中的 `PREFETCH` 也随之提前结束。
- 解码收在 `IDecodeBackend` 接缝后（`src/decode/` 下的 `decoder_backend.h` / `backend_select.*` / `decoder_cpu.*`）：适配器只定位压缩块，后端解字节流（none/PackBits/LZW/Deflate）或直接出像素（JPEG + `JPEGTables`）；`BackendSet` 按会话首选后端排序、逐候选尝试，非 CPU 后端失败计 `hardware_fallbacks` 后继续下探，CPU 失败才是真错误。
- D3D12 Video 是唯一的硬件后端（`src/decode/decoder_d3d12.*`，构建开关 `IMAGELOADER_WITH_D3D12`，默认关）：建无界面 D3D12 设备、取 `ID3D12VideoDevice`、枚举驱动真实提供的 decoder profile（挑哪一行由硬件无关的 `src/decode/profile_catalog.*` 与解析出的位深/色度共同决定，见 `docs/design.md` §7.2.2），并对具体块几何问 `D3D12_FEATURE_VIDEO_DECODE_SUPPORT`（NV12）；提交侧已实现 decoder/heap/视频命令列表/围栏与按 plane 的回读，NV12→RGBA 默认在 GPU 的计算着色器里做（与 CPU 的 Q32 定点式逐字节相同，`IMAGELOADER_D3D12_GPU_CONVERT=0` 可退回 CPU 换算，见 `docs/design.md` §7.2.6），HEVC 与 AV1 共用这套结构。夹具机的 Intel HD 530 驱动不暴露 `ID3D12VideoDevice`（`E_NOINTERFACE`），探测如实回报不可用，整条路径等同不存在（该机已不可达、未复验，且这类 `E_NOINTERFACE` 有一部分是默认适配器落到 WARP 造成的假否定，见 §7.2.2 的适配器选择）；UHD 630 可用并真解出了一帧。同一 codec 连续 3 次提交失败后，该 codec 的硬件声称被撤回（`GpuContext::Disabled`），`SupportsPixels` 转假、INFO 的硬件能力位随之熄灭，后续块直接由 libde265/dav1d 解码，只在 `LastWarning` 留一行原因；任一帧成功解码即清零连败，设备重建则重新给一次机会（`docs/design.md` §7.2.2）。
- 视口输出直写宿主缓冲：`RenderView` 按宿主 stride 采样落笔（`IVP_LOAD_CAP_SHARED_OUTPUT` 已置位，shared arena 无需二次拷贝），行尾 padding 不写，被新代次取代时未采样行清零并报 `PARTIAL`。
- `INFO` 如实描述后端：`backend_active` 是最近一次成功解码实际用的后端，`hardware_fallbacks` 只统计“非 CPU 后端尝试后失败”，`IVP_LOAD_CAP_HARDWARE_DECODE` 由已注册后端推导——当前是 CPU-only 构建，故该位为 0。
- 硬件路径的统计只记真实发生的事（design §7.2.4）：`gpu_peak_bytes` 由 `GpuContext::AddBytes/ReleaseBytes` 在每次提交前后成对记账，峰值即“单次提交瞬时占用”、稳态为 0；`GpuContext::Decodes()` 只在整幅画面走完提交→回读→NV12→RGBA→显示裁剪后 +1（契约无此字段，供测试与探测器用）；全 0 表面只累计 `WarningCount`，不改状态、不算回退。`decode_test` 与 `imageloader_hevc_test` 钉住“开关关闭时计数不动、每块后 GPU 记账归零”。
- NV12→RGBA 与软件路径逐字节对齐（design §7.2.5）：`src/decode/nv12_convert.cpp` 复用 `decoder_hevc_cpu` 的 BT.709 limited 公式（`LimitedUnit → lround(unit*65535) → 高字节`）与最近邻色度 `(x>>1, y>>1)`，实现是等价的 Q32 定点改写（每通道一次乘法加移位，比逐像素双精度快约 5.4 倍）；此前用的是 BT.601 整数表，亮度对、饱和色偏 20~40 级（N-11c 的 `mean |delta| 6.07` 就是它）。`decode_test` 用共享 YUV 夹具把转换层与软件路径重算结果逐通道比对，实测 `worst = 0`；`imageloader_nv12_test` 再把软件路径三步逐字复制进测试做逐像素门禁（CPU-only 与 D3D12 构建都跑）。
- NV12→RGBA 也可以在 GPU 上做（design §7.2.6）：`decoder_d3d12.cpp` 内嵌一个计算着色器（profile 按设备能力挑：≥FL 11_1 先 `cs_5_1`，否则先 `cs_5_0`，编不过换另一个，可用 `IMAGELOADER_D3D12_GPU_PROFILE` 钉住先试哪一个），把解码出的 NV12 surface 按平面读成 `R8_UNORM`/`R8G8_UNORM` 的 SRV，用与 CPU 同一批 Q32 表的**纯 32 位整数**式算出 RGBA，再回读 RGBA——`IMAGELOADER_D3D12_GPU_CONVERT=0` 退回 CPU 换算，默认开。等价性有差分记录：全部 256³ 三元组零差异，4K 硬件瓦片在开关开/关两次运行的 FNV-1a 相同；4K 整块 51~54 → 21.5 ms（UHD 630，池开、20 次均值；`READ_TILE` 的借用回读路径 22.3 ms，含宿主行拷），回读从 NV12 的 28 ms 降到 RGBA 的 16 ms。任何一步失败只让当前块回落到 CPU 路径，不算硬件失败。回收暖缓冲的池子（`src/tile_buffer_pool.h`，2 槽、单块 64 MiB）是宿主预算看不到的 scratch，常住上限 2×64 MiB，可用 `IMAGELOADER_TILE_POOL_MB` 往下调（`0` 关掉回收、退回每块新建），`imageloader_decode_test` 收尾会打一行 `host tile pool:` 供核对。
- 畸形容器有界拒绝：目录链/SubIFD 环用 visited + 限深处理，`tiles_x*tiles_y*planes` 有上限，越界瓦片偏移返回 `IVP_STATUS_IO_ERROR`、谎报的瓦片字节数返回 `IVP_STATUS_OUT_OF_MEMORY`，不会先按声明长度分配内存。
- JPEG XL 只做到容器与头部：`format_jpegxl.*` 认签名 box（`JXL ` + `0D 0A 87 0A`）与裸 codestream（`FF 0A`），box 遍历按各自长度推进并校验（`lbox==1` 读 64 位 XLBox、`lbox==0` 到文件尾），`jxlc` 与 `jxlp`（按序号拼接、要求最后一段标记唯一）取出 codestream，`jxll` 只接受 5/10；SizeHeader 按 18181-1 位序解析（位流字节内 **LSB 优先**，用 `bit_reader_lsb.h`，不能复用 HEVC/AV1 的 MSB 读取器；`small` 形式 `(u(5)+1)*8`、一般形式 2 位选择器 + 9/13/18/30 位偏置值、`ratio` 非 0 时按固定比例表导出宽度）。`PROBE`/`OPEN` 不解任何 group，源按单块无随机访问建模（全分辨率 + DC 1/8 两层，DC 由 `JxlDecoderFlushImage` 拿 DC 状态后按 8×8 盒平均缩出），超预算返回 `NEEDS_PRETILE`。

尚未实现：默认启用的硬件像素解码（D3D12 设备、HEVC/AV1 位流解析与提交都已就位，但按 `IMAGELOADER_D3D12_DECODE_HEVC`/`IMAGELOADER_D3D12_DECODE_AV1` 两个独立开关分别声称、默认都关，JPEG 无 D3D profile；NVDEC/NVJPEG 还没有）、JPEG XL 的预览帧（`PreviewHeader`）与 ImageMetadata（位深/alpha，DC 1/8 层已接）、J2K 的 ICC（`colr` method 2）色彩管理；两段式出图（DRAFT 粗层 + 稳定后 NORMAL 精修）只做到一半——DRAFT 只有选层放宽与 `APPROXIMATE` 语义，没有单次调用内的渐进补细节；持久化预瓦片、GPU 纹理缓存也还没做；`GPU` 预算字段已进契约并在 `INFO` 回传 `gpu_peak_bytes`，但还没有后端会长期占用它（D3D12 提交按期计账后立即释放）；TIFF Deflate 依赖 zlib（系统库优先，否则编 `third_party/zlib` 子模块，`-DIMAGELOADER_BUNDLED_ZLIB=OFF` 可关），两者都拿不到时 Deflate tile 明确报不支持。契约结构体仍以 SDK 发布的 `loader_contract.h` 为准，许可证门禁策略待定。

**不做 WebP**：WebP 的画布上限是 16383×16383，没有 tile、没有金字塔、也没有分辨率层，天然进不了“十亿像素 + 按瓦片取数”这条主线；为它维护一份 libwebp 子模块与一个“整帧解码后裁剪”的降级分支，收益低于成本。插件不再识别 RIFF/`WEBP`，这类文件按“无法识别的容器”拒绝，解码交给宿主自带的 WebP 支持。SDK 里的 `IVP_LOAD_CONTAINER_WEBP`/`IVP_LOAD_CODEC_WEBP` 常量保留但插件不实现，与 PNG 之外的其它降级格式同处理（PNG 仍保留，因为它是无依赖的轻量单图格式）。

大图基准（`-DIMAGELOADER_BUILD_BENCH=ON`，不进 CTest）：`imageloader_bench` 流式生成合成 tiled BigTIFF（默认 32768×32768、256 瓦片，约 3.2 GiB，空间不足时拒绝并提示 `--size`），再量 `OPEN` 耗时、各视口 p50/p95/max、`tiles_hit/decoded/missing`、`source_bytes` 与读盘吞吐，并用 1:1 `NEAREST` 小窗对照生成公式抽查像素。小尺寸自测：`imageloader_bench --size 4096 --views 8`。

硬件块基准（`-DIMAGELOADER_BUILD_HW_BENCH=ON` 且 `IMAGELOADER_WITH_D3D12=ON`，不进 CTest）：`imageloader_hw_bench <stream.265> <宽> <高> [次数] [线程]` 把一个硬件块拆成三种形态计时——`fresh`（每轮新建 33 MB 瓦片，回收池之前的样子）、`warm`（复用暖缓冲，方案 A）、`borrow + host copy`（transient 借用 + 一次行拷，方案 B，即 `READ_TILE` 未命中的真实路径），并同时打印 libde265 对照与四条 FNV-1a，所以任何提速都必须带着“字节没变”的证据一起出现。只对 ≥4K 有意义。

## 路线图

| 版本 | 内容 |
| --- | --- |
| v0.1 | 契约 v2：`PROBE` / `OPEN` / `INFO` / `READ_TILE` / `READ_VIEW` / `PREFETCH` / `CLOSE`；BigTIFF（tiled）；CPU 单线程解码与视口采样；共享内存输出；无缓存 |
| v0.2 | Windows 硬件解码（D3D12 Video；JPEG baseline；可选 NVDEC/NVJPEG）；GPU 视口合成与采样；GPU 纹理缓存 + CPU 缓存；`QUERY_SIZE`；多线程、预取与取消；CPU 回退 |
| v0.3 | LOD 选层与相邻层混合、渐进细化、`NATIVE_CROP`；stripped TIFF 金字塔；SVS / OME-TIFF / DICOM WSI；JP2/J2K/JPH 与内嵌 J2K/HTJ2K CPU 解码 |
| v0.4 | AVIF/HEIF grid 与非 grid 预算内路径；JPEG XL 整帧/预览与预算内金字塔；JPEG-LS；J2K/HTJ2K GPU Compute 评估；统计与调优 |
| v0.5 | JPEG XL group-selective 验证、预瓦片持久化/离线预处理工具、AVIF/HEIF 自动金字塔、更多 codec |

## 构建

需要 CMake 3.16+ 与 C++17 编译器；Windows 用 Visual Studio 2022，Linux arm64 用 `cmake/aarch64-linux-gnu.cmake` 交叉编译。SDK 子模块未检出时配置阶段直接报错并给出修复命令。

### 构建环境（Windows x64，本机实测）

下列组合已跑通 `configure` → `build` → `ctest`（7/7 通过），可作为复现基线：

| 组件 | 版本 / 位置 | 说明 |
|------|-------------|------|
| Windows | 10 专业版 19045 x64 | 插件与测试均为 x64 静态 CRT 构建 |
| CMake | 3.26.0-rc1（`D:\CMake\install\bin\cmake.exe`） | 生成器 `Visual Studio 17 2022`，`-A x64` |
| Visual Studio | 2022 17.13.35913.81（`D:\VStudio\install`） | MSVC 14.43.34808；插件与 dav1d 统一静态 `/MT`，绿色包不依赖 VC++ 运行库 |
| Ninja | 1.11.1（`D:\Ninja\ninja-win\ninja.exe`） | 仅供第三方 meson 工程（dav1d）使用 |
| Python | 3.12.0（`D:\Python\install\python.exe`） | 提供 meson |
| meson | 1.13.1（`D:\Python\install\Scripts\meson.exe`） | dav1d 构建驱动，`--vsenv` 自动激活上述 VS |
| nasm | 未安装 | dav1d 自动关闭汇编（`-Denable_asm=false`），功能完整、无 SIMD 优化 |

第三方编解码器（OpenJPEG、OpenJPH、libde265、dav1d）都以静态库链进 `imageloader_core`，产物不额外依赖 DLL；`dav1d` 用 `b_vscrt=mt` 构建，保证绿色包不依赖 VC++ 运行库。zlib 同理：系统库优先，找不到就把 `third_party/zlib` 子模块静态编进来（Windows 自身不带 zlib，所以这条路径是本机的实际路径），绿色包同样不多带一个 DLL。

```bat
git clone https://github.com/OpenMediaSource/imageloader.git
cd imageloader
git submodule update --init --recursive

rem 产物：build-win-x64\Release\imageloader_plugin.dll
scripts\build_windows.cmd -Arch x64

rem 或 arm64 / both；-Tests 额外编译并运行无界面契约测试与解码测试
scripts\build_windows.cmd -Arch both -Tests
```

只构建插件库（不运行脚本）：

```sh
cmake -S . -B build-win-x64 -G "Visual Studio 17 2022" -A x64
cmake --build build-win-x64 --config Release --target imageloader_plugin
```

AVIF/AV1 需要先构建 dav1d 静态库。dav1d 上游只有 meson 工程，仓库用 `scripts/build_dav1d.cmake` 作为 CMake 入口驱动 meson + ninja，两种用法等价：

```bat
rem 1) 单独构建，产物落在 build-dav1d\prefix
cmake -P scripts\build_dav1d.cmake

rem 2) 由主工程在 configure 阶段补建（一条命令可复现）
cmake -S . -B build-win-x64 -G "Visual Studio 17 2022" -A x64 -DIMAGELOADER_BUILD_DAV1D=ON
```

脚本依次做四件事：探测 `meson`（PATH 上没有就退回 `python -m mesonbuild.mesonmain`）与 `ninja`，缺失即带安装提示失败；`meson setup build-dav1d\obj third_party\dav1d --prefix=build-dav1d\prefix --default-library=static --buildtype=release --vsenv -Db_vscrt=mt -Denable_asm=<true|false> -Denable_tools/tests/examples/docs=false`（`--vsenv` 让 meson 自己激活 Visual Studio，不需要开发者命令提示符；缺 nasm 时 `-Denable_asm=false`）；`meson compile`；`meson install`。可覆盖的变量：`DAV1D_SOURCE_DIR`、`DAV1D_BUILD_DIR`、`DAV1D_INSTALL_PREFIX`、`DAV1D_ENABLE_ASM`（`AUTO`/`ON`/`OFF`，`AUTO` 在缺 nasm 时关汇编）、`DAV1D_USE_VSENV`。

产物默认在 `build-dav1d\prefix`（已被 `.gitignore` 的 `build-*/` 覆盖），CMake 会自动探测；也可以用 `-DDAV1D_ROOT=<prefix>` 指定其它安装前缀。找不到 dav1d 时配置只告警，AVIF 的 `PROBE`/`OPEN` 返回 `UNSUPPORTED`，不影响 HEVC/TIFF 等路径。

JPEG XL 走 libjxl（子模块 `third_party/libjxl`，钉 `v0.11.1`），它自带 CMake 工程，由主工程 `add_subdirectory` 直接静态编进插件，和 libde265/OpenJPH 一样。libjxl 自己还要三个嵌套子模块，必须在 clone 后一起拉下来：

```bat
git submodule update --init third_party/libjxl
git -C third_party\libjxl submodule update --init --depth 1 third_party/brotli third_party/highway third_party/skcms
```

三个嵌套子模块缺任意一个时，`third_party/libjxl/CMakeLists.txt` 在 configure 阶段就会失败，所以顶层 CMake 在建 target 之前先检查 `brotli/CMakeLists.txt`、`highway/CMakeLists.txt`、`skcms/skcms.cc`：缺了就只告警、跳过 libjxl，JPEG XL 的 `DecodeTile` 明确返回 `UNSUPPORTED`，其它格式不受影响。构建只取 `jxl_dec` / `jxl_threads`（测试额外取 `jxl_enc`），tools、viewers、examples、benchmark、manpages、doxygen、JNI、sjpeg、OpenEXR、JPEGLI 与 JPEG 重压缩路径全部关掉；`JPEGXL_ENABLE_SKCMS=ON` 让色彩管理用自带的 skcms，不再依赖系统 lcms2。子模块内网速慢时可改用 codeload 下载对应 commit 的 tar.gz 解到同一路径，编译只需要源码内容，三个目录的 pin 是 brotli `36533a8`、highway `457c891`、skcms `42030a7`。

构建开关：

- `IMAGELOADER_BUILD_TESTS`（默认 `OFF`）：额外产出 `imageloader_contract_test`、`imageloader_decode_test`、`imageloader_isobmff_test`、`imageloader_jpeg2000_test`、`imageloader_jpegxl_test`、`imageloader_dicom_test`，以及构建了 libde265 时的 `imageloader_hevc_test`。契约测试校验 opcode 编号、config kind 与契约版本一致性；其余测试用临时文件与 `tests/data` 夹具覆盖 TIFF/BigTIFF/PNG/JPEG/HEVC/AVIF/HEIF/JP2/JXL/DICOM 解码与探测、瓦片访问与 `READ_VIEW`。
- `IMAGELOADER_BUILD_BENCH`（默认 `OFF`）：额外产出 `imageloader_bench`，大图视口基准；生成多 GB 临时文件，故意不注册为 CTest 用例。
- `IMAGELOADER_BUILD_HW_BENCH`（默认 `OFF`，需 `IMAGELOADER_WITH_D3D12=ON`）：额外产出 `imageloader_hw_bench`，硬件块基准（fresh / warm / borrow 三形态 + 字节哈希 + libde265 对照）；需要认领 HEVC 的 GPU，故意不注册为 CTest 用例。
- `IMAGELOADER_WITH_LIBDE265` / `IMAGELOADER_WITH_DAV1D` / `IMAGELOADER_WITH_OPENJPEG` / `IMAGELOADER_WITH_OPENJPH`（默认 `ON`）：控制 HEVC / AV1 / JPEG 2000 / HTJ2K CPU 软件后端；缺失对应子模块或静态库时降级为不支持对应 codec（`DecodeTile` 明确 `UNSUPPORTED`），而不是半链接。
- `IMAGELOADER_WITH_LIBJXL`（默认 `ON`）：控制 JPEG XL CPU 软件后端（`src/decode/decoder_libjxl.*`）；子模块或其嵌套 brotli/highway/skcms 缺失时同样只降级为不支持 JPEG XL。
- `IMAGELOADER_BUNDLED_ZLIB`（默认 `ON`）：`find_package(ZLIB)` 找不到系统 zlib 时，用 `third_party/zlib` 子模块（pin `v1.3.1`）静态编进来供 TIFF Deflate 使用；关掉它又没有系统 zlib 时，Deflate tile 明确报不支持。子模块只编 `imageloader_zlib` 一个静态目标（直接编译 zlib 的 C 源，不跑它自己的 CMakeLists），产物仍是单个 `.lib`，绿色包不多带文件。
- `IMAGELOADER_BUILD_DAV1D`（默认 `OFF`）：`IMAGELOADER_WITH_DAV1D` 打开但探测不到 dav1d 静态库时，在 configure 阶段调用 `scripts/build_dav1d.cmake` 补建一次（`build-dav1d\prefix`）再重新探测；需要 meson + ninja 在 PATH 上。
- `IMAGELOADER_WITH_D3D12`（默认 `OFF`，仅 Windows）：唯一硬件后端 D3D12 Video（`gpu_context.*` / `decoder_d3d12.*` / `decode/nv12_convert.*` / `parser/hevc_parser.*` / `parser/av1_parser.*` / `decode/av1_dxva.*`），链接 `d3d12 dxgi dxguid d3dcompiler`（最后一个用于在运行期编译内嵌的 NV12→RGBA 计算着色器，`d3dcompiler_47.dll` 自 Win10 起随系统）；非 Windows 平台打开它直接 `FATAL_ERROR`。打开它**不会**让任何 codec 走硬件，只让 D3D12 后端注册并可被探测。
- `IMAGELOADER_D3D12_ADAPTER`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`）：把硬件后端钉到指定适配器，取值是 LUID（`0xHHHHHHHH:0xLLLLLLLL`）或适配器名字的子串（大小写不敏感），例如 `0x00000000:0x00015e78` 或 `GTX 960M`。不设它时后端按 `DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE` 逐块试，跳过软件/WARP 适配器，每个 codec 取第一块能服务它的卡（= 第一块同时拿到 `ID3D12Device` + `ID3D12VideoDevice` 且枚举出该 codec 的 profile 的卡，`docs/design.md` §7.2.2）——这一步是必需的：`D3D12CreateDevice(nullptr)` 拿的是 DXGI 默认适配器，在没有显示器接在独显上（或集显被禁用）的机器上默认值是 Microsoft Basic Render Driver，它 `QueryInterface(ID3D12VideoDevice)` 返回 `E_NOINTERFACE`，会把一台能解的机器误报成“没有硬件解码”。多卡机器上两块卡各能解不同 codec 时，后端会**同时**建两块卡的 device 并按 codec 路由（N-17c，见下一条）。
- `IMAGELOADER_D3D12_ADAPTER_HEVC` / `IMAGELOADER_D3D12_ADAPTER_AV1`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`）：按 codec 分别钉卡，取值与 `IMAGELOADER_D3D12_ADAPTER` 相同（LUID 或名字子串）。优先级：codec 自己的 pin > 通用 `IMAGELOADER_D3D12_ADAPTER` > 默认（第一块能服务该 codec 的卡）。钉中的卡没有这个 codec 时报 `pinned-without-codec`、指不到任何已枚举卡时报 `pinned-not-listed`，两种情况都**不会**偷偷换到别的卡，该 codec 这一轮就留在软件解码上；实际路由见 `imageloader_decode_test` 打的 `d3d12-video: N device(s): HEVC -> 0 <name> (pinned); AV1 -> 1 <name> (preferred)` 与 `d3d12 assignment: ...` 一行（`docs/design.md` §7.2.2 多卡那条）。
- `IMAGELOADER_D3D12_PROFILE` / `IMAGELOADER_D3D12_PROFILE_REPORT`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`）：前者把硬件后端钉到指定 decoder profile，取值是目录里的名字（`hevc-main`/`hevc-main10`/`av1-profile0`）或 GUID（`efd64d74-c9e8-41d7-a5e9-e9b0e39fa319`，带不带短横、大小写均可），只对驱动自己枚举到的 profile 生效，未枚举时报 `forced-profile-not-enumerated`；用于在不改代码的情况下试陌生 profile（配合 `imageloader_hw_bench` 或 `imageloader_decode_test` 看驱动到底接不接受这一帧）。后者设为 `1` 时把 `GpuContext::ProfileReport()` 打到 stderr：一行一个 profile（GUID + 命中的目录行或 “unknown” + 该 GUID 自己的 1080p/4K NV12 答案），是判断“这台机器为什么没有硬件解码”的第一手材料。默认都不设，即“按目录从驱动枚举里挑”。
- `IMAGELOADER_D3D12_GPU_PROFILE`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`）：取 `cs_5_0` 或 `cs_5_1`，钉住 GPU 换算着色器**先试**哪一个 profile（默认按设备的 feature level 选：≥11_1 先 `cs_5_1`，否则先 `cs_5_0`），编不过仍会换另一个；写成别的值时不改行为并在 stderr 说一次。存在的理由：两种 profile 在都编得过时逐字节等价（960M、FL 11_0 上实测 1080p/4K 与 CPU Q32 路径 0 差异），所以“先试另一个”的路径在能接受 5_1 的机器上只有靠这个开关才跑得到；配合 `IMAGELOADER_D3D12_TRACE=1` 打的 `gpu convert shader: <profile>` 看实际用了哪个（`docs/design.md` §7.2.6）。
- `IMAGELOADER_D3D12_POOL_MB` / `IMAGELOADER_D3D12_STAGING_MB`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`，默认各 `64`）：硬件路径的常驻对象池按用途分成两本预算，各有各的上限、各自淘汰、互不侵占。`_POOL_MB` 管 **device 本**——decoder+heap 对、NV12 surface、视频解码的 allocator+list 对，也就是一块瓦片的解码工作集；设 `0` 是整个池关掉（A/B 与回归用）。`_STAGING_MB` 管 **staging 本**——回读（READBACK）与位流上传（UPLOAD）缓冲，也就是搬运路径；设 `0` 是一块缓冲都不留。之所以要拆：4K 的一次回读就是 33 MB，和 surface 共用一个 64 MiB 上限时工作集顶到 60/64，`Trim()` 又会先淘汰 buffer，等于每块都在淘汰下一块要用的对象（`pool+record` 2.9~3.9 ms）；拆开后 4K 的 device 工作集只剩约 27 MB。staging 本的复用还带 **2× 浪费上限**：闲置缓冲只有落在 `[请求, 2×请求]` 内才被复用，否则新建——这样 1080p 请求不会占住 33 MB 的 4K 回读。两本预算在后端构造时锁存，`imageloader_decode_test` 会打 `d3d12 pool budgets: device … staging …`（**有 D3D12 设备就会打，不需要真解一帧**）与 `d3d12 pool: hits … misses … resident …` 两行；规则由 `imageloader_pool_ledger_test` 钉住（`docs/design.md` §7.2.4 双预算那条）。
- `IMAGELOADER_D3D12_GPU_VIEW` / `IMAGELOADER_D3D12_GPU_VIEW_MAX_MB`（运行期环境变量，可选，需 `IMAGELOADER_WITH_D3D12=ON`，默认 `开` / `256`）：视口采样搬到 GPU 的开关与预算（design §8.4.1）。落地的是三个核：**NEAREST**、**BILINEAR** 与 **AREA**，RGBA8 瓦片到 RGBA8 输出、单层、不接相邻层混合——覆盖的就是"100% 平移"（`AUTO` 在 1:1 选的正是 BILINEAR）与"缩小看全图"（`AUTO` 在缩小时选的正是 AREA）这两个交互主场景。三个核在 `imageloader_decode_test` 的夹具上都与 CPU 核**逐字节**相同（1:1 NEAREST/BILINEAR、含 alpha 的 3×1→512² 放大、2048²→512² 的 4×4 盒式缩小），测试另跑一帧报稳态耗时：2048² NEAREST 稳态约 12 ms、BILINEAR 合成段约 12 ms、AREA 4×4 缩小整帧 77.4 → 46.3 ms。≥4K 口径用 `imageloader_bench --width 3840 --height 2160 --compose 960x540,480x270,240x135,120x68`（`-DIMAGELOADER_BUILD_BENCH=ON`）量：3840×2160 整幅缩到 960×540，CPU 146.4 ms → GPU 78.0 ms，worst 1 / 2312 字节差；`--compose` 收逗号列表，一次量完 4×4、8×8、16×16、32×32 四档，整帧比值稳定在 **1.6×**、与缩小倍数无关——整幅缩小时 CPU 总抽头恒等于源像素数、GPU 也恒要整幅上传一次，两侧都只随源幅面变化，而 1.6× 是被两侧共担的约 60 ms 解码稀释后的结果，采样段本身约 5×。BILINEAR 不是开 sampler 的线性滤波，而是在着色器里复刻 CPU 的四抽头 `Σ(rgb·w·a)/Σ(w·a)` 归一，所以透明像素也对得上；AREA 复刻 `SampleArea` 的双层游标盒（首/末行与首/末列带部分重叠权重，输出 alpha 是覆盖度而非 1），因此抽头越界的边缘像素也一致。AREA 是否接手还要镜像 CPU 的取样门（`fw > 1` 且两轴 `ceil(min(fw,64)) ≤ 32`），不满足就回 CPU 的线性核。`=0` 整条关掉；`_MAX_MB` 限 atlas（覆盖区域纹理）尺寸，超了本帧回 CPU（深缩时覆盖区域可能整幅铺满，8192² ≈ 268 MB 会顶到默认预算）。是否值得走由 `WorthIt()` 按"NEAREST 4.7 / BILINEAR 40 ns/像素、AREA 按 `min(fw_x·fw_y, 4096) × 10 ns/抽头` vs (覆盖字节+输出字节)/2.5 GB/s + 1.5 ms"先判一次（三个系数都按本机实测校准，见 §8.4.1），估不准就按 CPU；判回归要看**稳态**口径 `--compose-cache --compose-reps 5`（瓦片缓存开着、丢掉一帧暖机、取中位，量的是采样段）：4K 1:1 BILINEAR 310–316 → 23–27 ms（≈12–13×），4K→960×540 的 4×4 盒 76–77 → 12.9–13.9 ms（≈6×）；`--compose-crop WxH[,WxH..]` 量的是**同尺寸 1:1 窗口**（居中等比裁切），也就是平移时真正跑的形态，成本只随窗口走：1280×720 / 1920×1080 / 2560×1440 / 3840×2160 窗口的 GPU 稳态是 4.4 / 8.1 / 13.2 / 23.4 ms（CPU 35.0 / 79.7 / 139.3 / 314.1 ms），拟合为 `t ≈ 2 × 帧字节 / 2.8 GB/s + 1.7 ms`——§15 那条 16 ms 的缓存命中预算按窗口算：≤1440p 窗口达标，只有 4K 窗口（33.2 MB）差在 4.1 GB/s 这条带宽线上；两个帧不一致时 bench 会打一行 `diff:`（首个差异位置、触及多少行/列）并可 `--compose-dump DIR` 把两帧落成裸 RGBA8；`IvpLoadViewInfo.decode_us`（契约 4）另把一次 `READ_VIEW` 拆成"取瓦片"与"采样+装配"两段，4K 冷帧实测 decoded 65.7 ms、两侧几乎相同，稳态 0.1–0.7 ms（缓存命中），差别就是采样段本身；`IMAGELOADER_D3D12_TRACE=1` 时每次跳过都打一行原因（含输出尺寸、滤镜与覆盖字节），`view_compose::GetStats()` 里有 `frames`/`fallbacks`/`error`。
- `IMAGELOADER_D3D12_DECODE_HEVC` / `IMAGELOADER_D3D12_DECODE_AV1`（默认都 `OFF`，需要 `IMAGELOADER_WITH_D3D12=ON`，否则各自 `FATAL_ERROR`）：每一个 codec 一个独立的能力声称开关，打开后该 codec 的 `SupportsPixels` 才为真、`DecodePixels` 才走硬件提交。只应在“这台机器的驱动真解出了一帧且像素可复核”之后打开；本仓库交付构建保持两者 `OFF`，原因是 AV1 在本机没有可验证的 profile（`HasProfile(AV1)=0`），HEVC 虽在 UHD 630 上真解出了一帧，且复跑确认与软件路径逐字节一致（两个几何均 `mean |delta| 0`，见 `docs/design.md` §7.2.5），但覆盖面还只有一台机器、一种 profile 与两个小几何，所以仍不开闸。交付等价树按 `cmake -S . -B build-d3d12-ninja -G Ninja -DCMAKE_BUILD_TYPE=Release -DIMAGELOADER_WITH_D3D12=ON -DIMAGELOADER_D3D12_DECODE_HEVC=OFF -DIMAGELOADER_BUILD_TESTS=ON` 配出来跑全套 CTest（`build-d3d12` 是 HEVC `ON` 的验证树，两者都要能过）；该树里 `ProbeD3d12` 仍会如实报出驱动的 HEVC Main profile（它回答的是“这台机器能不能解”，与编译期是否声称无关），而 `SupportsPixels(HEVC)` 为假、HEVC 块走 `libde265`。
- **D3D12 两棵树在本机（DESKTOP-OLPO378，MSVC 14.43 / CMake 3.26 / Ninja）上的实测**：交付等价树 = `build-d3d12-ninja`（Ninja、Release、`WITH_D3D12=ON`、`DECODE_HEVC=OFF`、`BUILD_TESTS=ON`），验证树 = `build-d3d12`（同开关、`DECODE_HEVC=ON`）；两棵树全量构建后 `ctest -C Release` 都是 **16/16**。三个坑都是实际踩到的：①**Ninja 构建必须在 `vcvars64.bat` 环境里跑**，否则连 `cstdint`/`atomic` 都找不到（VS 生成器由 MSBuild 自带这套环境，所以“VS 能编、Ninja 只报缺头文件”）；②只写 `-DCMAKE_CXX_COMPILER=cl` 不够：CMake 可能挑到 PATH 里的 MinGW `c++.exe`，那套没有 `d3d12video.h`，必须给 `cl.exe` 全路径；③同一次配置里 `rc` 找不到会让 try-compile 直接失败（`CMAKE_RC_COMPILER`、`CMAKE_MT` 也给 SDK 全路径）。HEVC `ON` 树在这台 960M 上的实测输出（`imageloader_decode_test`）正好是整条能力链的自检：`d3d12 backend: available (NVIDIA GeForce GTX 960M)`、`9 decoder profile(s)` + `HEVC Main profile absent`、`hevc main no/decodable no/tier 0`、`nv12 convert: worst channel delta vs the software path 0`、`host tile pool: limit 134217728 B`。
- D3D11：`IMAGELOADER_WITH_D3D11` 与 `IMAGELOADER_D3D11_DECODE_HEVC/_AV1` 已随 `decoder_d3d11.*` 一起删除（按“只用 D3D12”的口径，见 `docs/design.md` §7.2.3），老构建目录需要重新 configure。
- 源码用 `src/*.cpp` 的 `CONFIGURE_DEPENDS` glob 收集，新增解码/格式/视口阶段的文件不需要改 `CMakeLists.txt`。

`.github/workflows/ci.yml` 在 push/PR 上编译 Windows x64/ARM64、Linux x64/arm64、macOS arm64/x86_64，并在能本地执行的目标上跑契约测试；流水线只做编译，不加载插件、不解码真实图像。

## 目录规划

已落地：

```text
CMakeLists.txt                插件库、核心库与无界面测试构建定义
src/                          插件入口、容器探测、解码与视口管线
  loader_plugin_entry.cpp     ivPluginGetApiV1 + 握手 + opcode 路由
  loader_session.h/.cpp       实例、句柄表、七个操作的接入点
  loader_contract_names.h/.cpp opcode/config 名称（error_text 与测试共用）
  source.h/.cpp               容器识别、数据源与瓦片访问
  format_tiff.h/.cpp          TIFF/BigTIFF IFD/SubIFD、tile/strip 与像素解码
  format_single.h/.cpp        JPEG/PNG 单块容器适配
  format_hevc.h/.cpp          裸 HEVC（Annex B）单块容器适配
  format_isobmff.h/.cpp       AVIF/HEIF ISOBMFF、grid/alpha item 与 `thmb` 预览层
  format_jpeg2000.h/.cpp      JP2/J2K/JPH box、codestream 头与 SOT tile-part 索引
gpu_context.h/.cpp          D3D12 无界面设备、profile/逐块能力判定与 GPU 字节计账（仅 D3D12 构建）
  file_reader.h/.cpp          有界文件读取
  image_types.h               层与瓦片内部类型
  pixel_format.h/.cpp         像素格式转换与写入
  tile_cache.h/.cpp           内存瓦片 LRU 缓存
  view_renderer.h/.cpp        选层、采样、旋转/翻转与视口输出
src/decode/                   解码后端注册与各后端（CPU / libde265 / dav1d / D3D12）
  decoder_backend.h           解码后端接口
  backend_select.h/.cpp       后端注册、首选排序、逐候选尝试与回退计数
  decoder_cpu.h/.cpp          CPU 后端：none/PackBits/LZW/Deflate 与 JPEG
  decoder_tiff_codecs.cpp     PackBits/LZW/Deflate 与块解码
  decoder_stb.cpp             JPEG/PNG 字节解码
  decoder_hevc_cpu.h/.cpp     libde265 HEVC 软件解码后端
  decoder_dav1d.h/.cpp        dav1d AV1 软件解码后端
  decoder_openjpeg.h/.cpp     OpenJPEG JPEG 2000 软件解码后端（单 tile / 整层 + DWT 层 + 色彩与 decode area）
  decoder_openjph.h/.cpp      OpenJPH HTJ2K 软件解码后端（整层解码，tile 由适配器裁剪）
  decoder_libjxl.h/.cpp       libjxl JPEG XL 软件解码后端（整帧解码，色彩不转 CMS）
decoder_d3d12.h/.cpp        D3D12 硬件后端：设备、profile、逐块判定、decoder/heap/命令列表/围栏与按 plane 回读
av1_dxva.h/.cpp             DXVA_PicParams_AV1/DXVA_Tile_AV1 填充（仅 D3D12 构建）
  decoder_d3d12.h/.cpp        D3D12 Video 接缝：设备、profile 枚举与逐块能力判定（不声称解码）
src/parser/                   HEVC/AV1 位流解析（与解码后端分开）
  bit_reader.h/.cpp           MSB-first 位读取与 NAL 切分
  bit_reader_lsb.h            LSB-first 位读取（JPEG XL 专用）
  hevc_headers.h/.cpp         无 DXVA 依赖的 SPS/PPS 解析（始终编译）
hevc_parser.h/.cpp          HEVC 访问单元与 DXVA 参数填充（仅 D3D12 构建）
av1_parser.h/.cpp           AV1 OBU/序列头/帧头/tile group 解析（仅 D3D12 构建）
tests/contract_test.cpp       契约编号与版本一致性校验（headless）
tests/decode_test.cpp         TIFF/BigTIFF/PNG/JPEG/HEVC 与 READ_VIEW 测试
tests/av1_test.cpp            AV1 解析器字段级断言（`av1_profile0.obu` 与 `avif_still.avif`）
tests/hevc_test.cpp           HEVC 软解与 ffmpeg 重建基准比对
tests/isobmff_test.cpp        AVIF/HEIF probe/open/解码、alpha、`thmb` 预览层与畸形输入测试
tests/jpeg2000_test.cpp       JP2/J2K 头部、DWT 层映射、单 tile 像素解码、HTJ2K 整层裁剪、TIFF 内嵌 J2K 与畸形码流测试
tests/jpegxl_test.cpp          JPEG XL 签名/box 遍历、SizeHeader、真实码流位序黄金向量、畸形 box，libjxl 编码→解码往返像素测试，以及 DC（1/8）层的盒平均与缩小视口选层
tests/bench_view.cpp          合成大图生成 + 首屏/命中/传输量基准（可选）
cmake/aarch64-linux-gnu.cmake Linux arm64 交叉编译工具链
scripts/build_windows.cmd     Visual Studio 2022 本地构建
scripts/build_dav1d.cmake       dav1d 静态库构建（AVIF/AV1 需要）
.github/workflows/ci.yml      三平台编译门禁 + 契约测试
third_party/stb               JPEG/PNG 解码支持与许可证
third_party/libde265          HEVC 软件解码子模块（pin v1.1.3）
third_party/dav1d             AV1 软件解码子模块（pin 1.5.5）
third_party/openjpeg          JPEG 2000 软件解码子模块（pin v2.5.3）
third_party/openjph           HTJ2K 软件解码子模块（pin 0.33.0）
third_party/libjxl            JPEG XL 软件解码子模块（pin v0.11.1，嵌套 brotli/highway/skcms）
third_party/zlib              zlib 子模块（pin v1.3.1，系统无 zlib 时的 TIFF Deflate 兜底）
third_party/image-plugin-sdk  SDK 子模块（pin sdk-v1.5.0，加载契约来自这里）
docs/design.md                设计文档（契约、数据模型、解码与视口管线）
```

## 子模块

```bash
git submodule add https://github.com/OpenMediaSource/image-plugin-sdk.git third_party/image-plugin-sdk
cd third_party/image-plugin-sdk && git checkout sdk-v1.5.0
```

HEVC 的 libde265（`third_party/libde265`，pin `v1.1.3`）、AV1 的 dav1d（`third_party/dav1d`，pin `1.5.5`）、JPEG 2000 的 OpenJPEG（`third_party/openjpeg`，pin `v2.5.3`，直接引用上游 `uclouvain/openjpeg`，不 fork）、HTJ2K 的 OpenJPH（`third_party/openjph`，pin `0.33.0`，直接引用上游 `aous72/OpenJPH`，不 fork）与 JPEG XL 的 libjxl（`third_party/libjxl`，pin `v0.11.1`，直接引用上游 `libjxl/libjxl`，不 fork；嵌套 brotli/highway/skcms 必须一起初始化）也是子模块；zlib（`third_party/zlib`，pin `v1.3.1`，直接引用上游 `madler/zlib`，不 fork）同样是子模块，只在系统没有 zlib 时启用（Windows 恒走这条路径），因此 `git submodule update --init --recursive` 之后 TIFF Deflate 即可用；dav1d 是 meson 工程，首次构建前运行 `scripts/build_dav1d.cmake` 生成静态库。OpenJPEG、OpenJPH 与 libjxl 都在其子目录里以 `add_subdirectory` 构建，configure 期间临时把 `CMAKE_TRY_COMPILE_TARGET_TYPE` 设为 `STATIC_LIBRARY`（否则 OpenJPEG 的 `check_include_file` 会在本机卡在 try_compile 链接上），并强制 `BUILD_SHARED_LIBS=OFF`；OpenJPH 额外关掉命令行工具、TIFF 支持、测试与 stream expander，libjxl 额外关掉 tools/viewers/examples/benchmark/manpages/doxygen/JNI/sjpeg/OpenEXR/JPEGLI 与 JPEG 重压缩。zlib 不走它的 CMakeLists（那一步会把子模块里被跟踪的 `zconf.h` 改名成 `zconf.h.included` 再生成一份，等于永久弄脏第三方目录），改由顶层 CMake 以 `imageloader_zlib` 静态目标直接编译它的源文件并 `add_library(ZLIB::ZLIB ALIAS ...)`，头文件用子模块自带的 `zconf.h`；`/W0` 让 vendored C 代码不受本项目的告警等级约束。宿主与插件必须 pin 同一个 SDK tag，否则握手会以明确的版本错误失败，而不是半工作状态。

## 许可

待定。
