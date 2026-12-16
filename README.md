# ImageLoaderPlugin

ImageViewer 的**十亿像素级大图加载与解码插件**。它以**进程外插件**的形式工作：宿主在独立沙箱进程中加载 `imageloader_plugin.dll`，完成 `HELLO` 握手后按视口逐块请求瓦片（tile），插件负责容器探测、金字塔索引、分块解码与瓦片缓存。

插件实现 [ImagePluginSDK](https://github.com/OpenMediaSource/image-plugin-sdk) 定义的契约，不是自己的一套私有接口；本仓库不携带任何契约声明的副本，只按 SDK 的 `include/` 编译。与 `imagegl-plugin`（GPU 算子）同构：独立仓库、独立 pin 的 SDK 子模块、由 `ivplugin-host` 沙箱加载、只导出 `ivPluginGetApiV1` 一个符号。

## 要解决的问题

现有 `Image::ImRead` 走「整个文件解码进一块 `Mat`」的路径，代价随像素数线性上升：

| 图像尺寸 | 像素数 | RGBA8 常驻 | 实际可行性 |
| --- | --- | --- | --- |
| 8000 × 6000 | 0.48 亿 | 0.19 GB | 常规路径可接受 |
| 16384 × 16384 | 2.7 亿 | 1.07 GB | 已接近 32 位进程与桌面内存的舒适区上限 |
| 32768 × 32768 | 10.7 亿 | 4.29 GB | 整幅解码不可行 |
| 100000 × 100000 | 100 亿 | 40 GB | 必须换模型 |

十亿像素的关键不是「解码更快」，而是**不解码用不到的部分**：显示 4K 视口只需要约 800 万像素，数据量与整幅相差三个数量级。因此插件以「数据源 + 金字塔 + 瓦片」为一等公民，解码按块发生、结果按块缓存、跨进程按块传输。

## 能力边界

负责：

- 容器探测：只读文件头与索引，给出层数、每层尺寸、瓦片网格、压缩方式，不解码像素
- 数据源打开与索引：按需解析 IFD / 目录，建立瓦片偏移表，不整幅读入
- 单块解码：一次请求一块（含边缘不整块），输出规整到 `IVP_FORMAT_*`
- 瓦片缓存：进程内 LRU，按字节计预算，命中不走解码
- 传输优化：支持 `IVP_BUFFER_FLAG_QUERY_SIZE` 两段式分配与大瓦片共享内存零拷贝
- 并行与取消：多瓦片并行解码，响应 `IvpPluginApi::cancel`

不负责：

- 显示、缩放交互、视口裁剪（ImageViewer App 侧）
- GPU 算子、色调映射、格式转换等逐像素处理（`imagegl-plugin`）
- 普通小图格式的日常读写（`ImageViewLib` 的 `ImRead` / `ImWrite` 已覆盖）

## 契约落位

SDK 的 9 个标准 opcode 语义都是「已有整幅缓冲，做一次变换」，没有「按坐标取一块已解码像素」的语义；用 `IVP_OP_SCALE` 一类去承载加载会把缓冲约定搅混。加载能力因此放在 **vendor 空间**，不新增导出符号、不改 `IVP_PLUGIN_ABI_VERSION`：

| opcode | 名称 | 作用 | buffer 约定 |
| --- | --- | --- | --- |
| `IVP_OP_VENDOR_BASE + 1` | `IVP_LOAD_PROBE` | 只读头部/索引，返回层与瓦片描述 | `[0]` 输出：描述结构 |
| `+ 2` | `IVP_LOAD_OPEN` | 打开数据源，返回实例内句柄 | `[0]` 输出：句柄 |
| `+ 3` | `IVP_LOAD_INFO` | 查询某层/某瓦片的元信息 | `[0]` 输出：描述结构 |
| `+ 4` | `IVP_LOAD_READ_TILE` | 解码一块瓦片 | `[0]` 输出：像素（可 `QUERY_SIZE`）|
| `+ 5` | `IVP_LOAD_PREFETCH` | 预取提示，不返回像素 | 无 |
| `+ 6` | `IVP_LOAD_CLOSE` | 释放句柄 | 无 |

要点：`IVP_CAP_BIT(op)` 是 `1u << (op - 1)`，vendor opcode 落在 `0x10000` 之后无法用该宏表达能力位，所以握手时只置 `IVP_CAP_VENDOR`，具体支持的 vendor op 由 `IVP_LOAD_INFO` 的版本字段回报。配置块走 `IVP_CONFIG_VENDOR_BASE + n`，结构体全部 POD 且带 `struct_size`，字段只追加。

细节（每个 op 的 config 与输出布局、句柄表、缓存与线程模型、格式支持矩阵、性能目标、开放问题）见 [`docs/design.md`](docs/design.md)。

## 状态

**设计阶段。** 本仓库当前只有 README 与设计文档，没有可编译代码；契约扩展的结论也尚未反馈到 SDK 与宿主侧。

## 路线图

| 版本 | 内容 |
| --- | --- |
| v0.1 | `PROBE` / `OPEN` / `INFO` / `READ_TILE` / `CLOSE`；BigTIFF（tiled）单线程同步解码，无缓存 |
| v0.2 | 瓦片 LRU 缓存、`QUERY_SIZE` 两段式输出、共享内存传输、多线程并行 tile |
| v0.3 | 金字塔生成与持久化（stripped TIFF、单块 JPEG/PNG 转瓦片金字塔）；SVS / DICOM WSI |
| v0.4 | 异步预取队列、更多容器（JPEG XL / HEIF 分块）、统计与调优参数 |

## 目录规划

```text
docs/design.md          设计文档（当前唯一的实质内容）
src/                    插件入口与瓦片管线（待实现）
  loader_plugin_entry.cpp  ivPluginGetApiV1 + vendor op 分发
  source.cpp             容器探测、索引与句柄表
  tile_decoder.cpp       单块解码与像素规整
  tile_cache.cpp         LRU 缓存
include/imageloader/    插件内部接口（不是契约的一部分）
third_party/image-plugin-sdk  SDK 子模块（计划 pin 到 sdk-v1.1.0）
```

## 子模块

```bash
git submodule add https://github.com/OpenMediaSource/image-plugin-sdk.git third_party/image-plugin-sdk
cd third_party/image-plugin-sdk && git checkout sdk-v1.1.0
```

宿主与插件必须 pin 同一个 SDK tag，否则握手会以明确的版本错误失败，而不是半工作状态。

## 许可

待定。
