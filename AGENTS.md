# AGENTS.md — imageloader 开发指引

本文件面向在本仓库中工作的 AI/自动化代理与开发者。开始修改前先读本文件、`README.md` 与 `docs/design.md`；契约细节以 `docs/design.md` 为准。

## 项目概览

imageloader 是 ImageViewer 的**十亿像素级大图硬件加速解码与视口采样传输插件**：

- 以进程外插件形式由 `ivplugin-host` 沙箱加载，只导出 `ivPluginGetApiV1`。
- 负责容器探测、索引、硬件优先的分块解码、金字塔选层、视口采样缩放与共享内存输出。
- 契约来自独立仓库 `image-plugin-sdk`；本仓库不复制 SDK 头文件或契约声明。

依赖方向：

```text
ImageViewer 宿主
    -> ivplugin-host（沙箱）
        -> imageloader_plugin.dll（本仓库）
            -> image-plugin-sdk（C ABI，只读依赖）
```

不要反向依赖 `ImageViewer` 源码或宿主内部结构。

## 当前状态（重要）

**v0.1 CPU 加载与视口路径、HEIF/AVIF 容器与 HEVC/AV1 软件解码、JPEG 2000 容器与 OpenJPEG 单 tile 像素解码、`colr`/`cdef`/`pclr`/`cmap` 色彩与调色板处理、`DecodeRegion` 视口裁剪、HTJ2K 整层解码与裁剪、TIFF 内嵌 J2K/HTJ2K（33003/33004/33005/34712）、stripped TIFF 内存金字塔、JPEG XL 容器与 SizeHeader 探测、libjxl 像素解码、D3D12 Video 真提交与按 plane 回读已实现，硬件像素解码**提交可用但默认不声称**（HEVC/AV1 由两个 per-codec 开关控制，NVDEC/NVJPEG 待接入）。** 仓库可编译 `imageloader_plugin.dll`，并跑通 `imageloader_contract_test`、`imageloader_decode_test`、`imageloader_hevc_test`、`imageloader_isobmff_test`、`imageloader_jpeg2000_test` 与 `imageloader_jpegxl_test`（libde265、dav1d、OpenJPEG 与 OpenJPH 可用时，CPU-only 与 D3D12 两套构建）。

- `PROBE` / `OPEN` / `INFO` / `READ_TILE` / `PREFETCH` / `CLOSE` / `READ_VIEW` 已接入真实数据源、句柄表、取消记录与内存瓦片缓存到 `Session`；不要把 opcode 分支加回入口文件。
- 每个 `Session` 持一个工作池（`src/thread_pool.*`，线程数 `clamp(hw-1,1,8)`）：`READ_VIEW` 的缺块在池里并行解码、主线程按 `(level,tx,ty)` 聚合，采样阶段再按目标行带投回同一个池（行带互不重叠、每带只写自己那段 `dst`），像素与线程数无关；`PREFETCH` 只排队不阻塞 `invoke`（按 `max(8 MiB, 预算/4)` 估算截断、超出预算的前缀静默丢弃），其后端 job 由 `JobTracker` 跟踪，`CLOSE` 会等该句柄的在途 job 释放文件后才删句柄。
- 池内线程再调用池时退化为内联循环（`thread_local` 标记），避免自死锁；解码路径不得重新引入包住整块解码的全局锁——只锁索引表、缓存与 stb 全局失败原因这类真正共享的状态。
- `IvpLoadViewRequest::view_id` 是宿主手势代次，`ViewGeneration` 单调记录（0 表示未指定、恒为最新）：`READ_VIEW` 开头的 `Begin` 让旧请求在 `decode_one` 与采样循环里被判为过期，丢掉的瓦片计入 `tiles_missing` 并返回 `IVP_LOAD_INFO_PARTIAL`；`PREFETCH` job 记住排队时的代次，新代次到达即提前结束。新增并发路径时沿用这套「代次检查」，不要用时间戳或请求 id 猜新旧。
- TIFF/BigTIFF（tiled/stripped、未压缩/PackBits/LZW/Deflate、Predictor、Planar、调色板、JPEG tile/JPEGTables、内嵌 J2K/HTJ2K）与单块 JPEG/PNG 解码。Deflate 由 zlib 提供：`find_package(ZLIB)` 优先，找不到就编 `third_party/zlib` 子模块（`IMAGELOADER_BUNDLED_ZLIB` 默认 ON，Windows 恒走这条），两者都没有时 Deflate tile 报 `UNSUPPORTED`。单块 `PROBE`/`OPEN` 只解析 JPEG SOF / PNG IHDR+tRNS，不整文件解码；PNG `tRNS` 会报告 alpha 格式。
- `READ_VIEW` 选层采样/旋转/翻转/裁剪/放大/越界/缓存统计已实现；AREA 对越界采样按透明黑计权，AREA 与双线性混合使用预乘 alpha，无 alpha 输出合成到黑底，`DRAFT` 允许比比例规则再粗一层（放大倍数 ≤ 2）并置 `APPROXIMATE`，若与 `NORMAL` 同层且 1:1 则不置位（两段式，见 design §8.5）。`READ_TILE`/`READ_VIEW` 输出各有默认 256 MiB 预算。
- 瓦片像素有两种存放方式（design §7.2.6）：`pixels`（自有）或 `borrowed` + `keep_alive`（借用后端的映射内存，只有 readback 这条路径会这么给）。读像素一律走 `Data()`/`Bytes()`，不要直接碰 `pixels`。三条硬规矩：借用瓦片**不入 `TileCache`**（`Source::GetTileImpl` 只放行 owned 瓦片，`GetTile` 对非 transient 调用会先 `Materialize()` 一次）、**不被采样**（`view_renderer`/`pixel_format` 只能拿到 materialize 过的瓦片；WC 内存只有 2.8 GB/s）、**只读一次**（`READ_TILE` 走 `Source::GetTileTransient`，未命中的借用瓦片拷进宿主 arena 后立即释放，命中仍走缓存）。`GetTileTransient` 只置 `transient`、不传 `no_cache`：缓存查找照做，命中返回缓存里的 owned 瓦片；未命中的瓦片即便退回 owned（带 crop）也不入缓存。瓦片缓冲回收池（`src/tile_buffer_pool.h`）是进程级单例，2 槽、单块 64 MiB、常住上限 2×64 MiB，`IMAGELOADER_TILE_POOL_MB` 只能往下调（`0` 关掉、高于默认夹回默认）——这块是宿主预算看不到的 scratch，改它时不要顺手把上限抬到预算之上；`imageloader_decode_test` 收尾那行 `host tile pool:` 是核对常住量的唯一入口。新增后端若想支持借用，必须同样只在 `out.transient` 为真时才给，并且把保活放进 `keep_alive`。
- 瓦片缓冲回收（`TileBufferPool`，2 槽、单块 64 MiB 上限）只服务于「新瓦片不要每次缺页 33 MB」：`Take()` 回来的是 **size 0、capacity 保留**的缓冲，调用方必须自己 resize/assign 才有效；瓦片构造走 `Source` 里的 `MakeTile()`（自定义 deleter 归还容量），不要用裸 `make_shared<DecodedTile>()` 造缓存瓦片，也不要在后端里 `out = std::move(local)` 覆盖掉调用方的缓冲。
- `READ_VIEW` 直接写宿主输出缓冲（`RenderView` 收 `dst + stride`，`CAP_SHARED_OUTPUT` 已置位）：不要再引入私有整幅缓冲或逐行 `memcpy`；行尾 padding 不写，被取代而提前退出时未采样的尾部行必须清零，别把 arena 旧内容当本帧返回。
- INFO 的三个后端字段必须算出来、不能写死：`backend_active` = `SourceStats::last_backend`（`BackendSet::LastBackend()`）、`hardware_fallbacks` = `BackendSet::Fallbacks()`（只在“非 CPU 后端声称支持后失败”时 +1）、`IVP_LOAD_CAP_HARDWARE_DECODE` 由 `HasHardwareBackend()` 推导。宿主首选了未注册的后端按 §7.1 降级 CPU，不计回退。
- 采样热路径是网格化的（P1-6）：每层已解码瓦片摊成稀疏网格，抽头只做索引；改 `view_renderer` 时不要退回逐抽头 `unordered_map` 查找与逐通道 switch。采样还按目标行带并行（P1-9）：行带只写自己那段 `dst`、只清自己未采样的行——不要改成共享累加器，也不要在两条带里写同一行。
- 解码已抽出后端接缝（`IDecodeBackend` + `BackendSet`，见下「格式与后端要点」）：`FormatAdapter` 只做块定位与 predictor/planar 交织，熵解码与像素产出都在后端；新增硬件后端只注册、不改 `format_tiff`。
- 内存预算由宿主下发（`IvpLoadOpenRequest` / `IVP_LOAD_SET_BUDGET`，能力位 `IVP_LOAD_CAP_HOST_BUDGET`）：下限 32 MiB、过小抬到下限而不报错，预取预算为 `max(8 MiB, 预算/4)`。
- 相邻层混合：`PlanView` 在选定层 `footprint > 1` 且更细层存在时给出 `blend_level` 与 `log2(footprint)` 权重，`RenderView` 为两层各取一次瓦片（槽位带层号）后逐像素在预乘空间混合；只有真正混合时才置 `IVP_LOAD_INFO_LOD_BLEND`，`NEAREST`（含 DRAFT）不混合。启用混合时 `tiles_hit/tiles_decoded/tiles_missing` 统计的是两层合计。
- J2K 的 ICC（`colr` method 2）色彩管理、持久化预瓦片与真实 GPU 纹理缓存（视口合成已落地，见下面的规则条；GPU 纹理跨帧复用按方案 B 不做）尚未实现，对应格式应明确返回不支持；`preferred_backend` 目前是会话级提示，`HARDWARE`/`GPU_COMPUTE` 会落到 CPU 且**不**计回退（那是“没有能力”，不是“硬件失败”）。AVIF/HEIF 与 HEVC/AV1 软件解码已接入，JPEG 2000 的容器与分级探测、OpenJPEG 单 tile、色彩/调色板/视口裁剪与 OpenJPH HTJ2K 像素、TIFF 内嵌 J2K/HTJ2K、JPEG XL 容器与 SizeHeader 探测与 libjxl 像素解码、DICOM WSI 分片均已接入（见下）。
- **WebP 是明确不做**：画布上限 16383×16383、无 tile/无金字塔/无分辨率层，只可能是“整帧解码后裁剪”的降级路径，为它引入 libwebp 子模块与一个适配器不划算。`src/source.cpp` 不再有 RIFF/`WEBP` 分支（`.webp` 落到“unrecognized image container”），SDK 的 `IVP_LOAD_CONTAINER_WEBP`/`IVP_LOAD_CODEC_WEBP` 常量保留但不实现。`tests/hevc_test.cpp` 仍拿 `IVP_LOAD_CODEC_WEBP` 当“所有后端都不声称的 codec”做拒绝断言，这是常量用途，不是格式支持——不要据此把 WebP 加回来。
- JPEG 2000 容器在 `src/format_jpeg2000.*`：`PROBE`/`OPEN` 只读 JP2 box（`ftyp` brand 判 `jph `、`jp2c` 偏移）或裸 codestream 的 `SIZ`/`COD`/SOT，每个 tile-part 只读 12 字节，从不解析 packet 数据；DWT 分辨率层映射成契约层（尺寸与 tile 按 `2^r` 同比减半、`footprint = 2^r`、`IVP_LOAD_LEVEL_RESOLUTION_LEVELS`，`SourceFlags` 置 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`），单 tile 码流置 `SINGLE_BLOCK | NO_RANDOM_ACCESS`。**无 J2K 后端（子模块缺失或 `IMAGELOADER_WITH_OPENJPEG=OFF`）时 `DecodeTile` 仍返回 `UNSUPPORTED`**——不要伪造成功；HT 码流同理看 `IMAGELOADER_WITH_OPENJPH`。上限：分量 ≤ 4、分辨率层 ≤ 33、tile ≤ 2^20、tile-part ≤ 65536、单 tile-part ≤ 256 MiB、边长 ≤ 2^30。测试 fixture 为 `tests/data/j2k_still.jp2`、`j2k_raw.j2k`、`j2k_rgb16.jp2`、`j2k_ht.jph`、`tiff_j2k.tif`（33005）、`tiff_j2k_ycbcr.tif`（33003，样本是 RGB），断言在 `tests/jpeg2000_test.cpp`。`jp2h` 里 `colr`（enumCS 16/17/18，method 2 的 ICC 保持未声明）、`cdef`（Typ 1 alpha 生效，Typ 2 premultiplied 拒绝）、`pclr`/`cmap`（单索引分量展开；映射跨多分量时不认作索引）解析成 `Jpeg2000Header::colour_space`/`alpha_component`/`palette`/`palette_indexed`。
- JPEG 2000 像素由 `src/decode/decoder_openjpeg.*` 解（OpenJPEG 子模块 `third_party/openjpeg`，pin `v2.5.3`，直接引用上游、不 fork，`Kind()=CPU`，只声称 `JPEG2000`）。**单 tile 必须用 `opj_get_decoded_tile(codec, stream, image, tile_index)`**：`opj_decode` 会按整幅 grid 建图并返回整幅尺寸（实测取一个 64×64 tile 得到 256×192）。适配器把“主头（到第一个 `SOT`）+ 该 tile 的全部 tile-part + `EOC`”拼成迷你码流，`DecodeBlockRequest` 的两个 wavelet 专用字段 `resolution_reduction`（= 层索引，`2^r`）与 `tile_index`（全局 `Isot`）由 `format_jpeg2000` 填，层用 `opj_set_decoded_resolution_factor`（在 `opj_read_header` 之后设）。分量 1/2/3/4 = 灰度/灰度+alpha/RGB/RGBA，MCT 由 OpenJPEG 反变换，子采样按比例最近邻上采样，位深归一化到 16 位后 `WriteRgba16`。`request.colour_space == kDecodeColourSycc` 时按 T.800 附录 E 做逆矩阵（分量先归一化到 [0,1]、chroma 减 0.5），`request.alpha_component` 指定 opacity 分量，`request.palette` 非空时用 `Jpeg2000PaletteLookup` 展开索引（分量数必须为 1，索引越界报错而不是夹取）。视口裁剪：`request.area_*` 是参考网格绝对坐标（`area_width/height = 0` 表示整块），有值时先 `opj_set_decode_area`；层 tile 缩到不足 2 像素时（最粗层）`request.tile_index` 传 `kWholeImageTile`，后端改用 `opj_decode` 整幅。CMake 集成有两条硬约束：`add_subdirectory` 前后成对设置/恢复 `CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY`（否则 OpenJPEG 的 `check_include_file` 会在本机卡在 try_compile 链接上），include 要显式加 `third_party/openjpeg/src/lib/openjp2` 与 `build/openjpeg/src/lib/openjp2`。本机 HTTPS 拉这个包会卡在 objects 0 字节，子模块只能走 SSH 443 拉取。
- HTJ2K 像素由 `src/decode/decoder_openjph.*` 解（OpenJPH 子模块 `third_party/openjph`，pin `0.33.0`，直接引用上游 `aous72/OpenJPH`、不 fork，`Kind()=CPU`，只声称 `HTJ2K`）。**OpenJPH 没有 tile/ROI 选择**，只有 `read_headers` → `restrict_input_resolution(skip_data, skip_recon)` → `set_planar` → `create` → `pull(comp)` → `close`；单 tile 迷你码流会被它判为码流不完整（`ojph error 0x00030092 ... error reading from file`），`opj_*` 也解不了 HT 块编码。故 `format_jpeg2000` 的 HT 分支是**整层解码 + 裁剪**：按 `(level, format)` 缓存该分辨率层的整幅缩小图（`HtLevelImage` + `std::mutex`，换层即替换），同层各 tile 从缓存按 `(tx,ty)` 裁剪；层像素 > `max_pixels` 或码流 > `kMaxSingleImageBytes` 时返回 `OUT_OF_MEMORY`（会话层映射 `NEEDS_PRETILE`），**不要退回静默整幅解码**。输出只支持 4:4:4 与位深 ≤16；OpenJPH 的可逆路径已对无符号分量做 DC 电平搬移，只对 signed 分量补回偏移。CMake 同样成对设置 `CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY` 并强制 `BUILD_SHARED_LIBS=OFF`，关掉 `OJPH_BUILD_EXECUTABLES/OJPH_ENABLE_TIFF_SUPPORT/OJPH_BUILD_TESTS/OJPH_BUILD_FUZZER/OJPH_BUILD_STREAM_EXPAND`。fixture 为 `tests/data/j2k_ht.jph` + `j2k_ht_rgb8.raw`（`ojph_compress` 用可逆 5/3 压 ffmpeg `testsrc2`，故解码必须与源完全一致）。
- TIFF 内嵌 J2K/HTJ2K（`Compression` 33004/33005/34712）在 `src/format_tiff.cpp` 的 `TiffAdapter::DecodeJpeg2000Tile`：WSI 风格 TIFF 每个 tile 存的是一份**完整 JP2 文件**，绝不能把整块字节直接喂给解码器。定位靠 `format_jpeg2000` 新增的 `LocateJpeg2000Payload(data, size, Jpeg2000Payload&, error)`：裸码流（`FF4F`）直接用；boxed 载荷按每个 box 自身长度跳过（`lbox==1` 读 64 位 XLBox、`lbox==0` 到末尾，长度一律对剩余字节校验、box 数受 `kMaxBoxes` 约束），命中 `jp2c` 取负载区间后在 4096 B 有界前缀里读 `SIZ` 的 `Rsiz`（`0x4000` → HT）与参考网格宽高。`DecodeJpeg2000Tile` 里：`planar != 1` 明确不支持；**`33003`（Aperio “JPEG 2000 YCbCr”，存 sYCC）只在压缩标签与 `PhotometricInterpretation = 6` 同时成立时按 sYCC 解**，否则按 RGB（`tiff_j2k_ycbcr.tif` 就是这种“标签写 33003、样本是 RGB”的文件）；空 tile 返回清零图；`loc.size > kMaxCompressedTileBytes` → `OUT_OF_MEMORY`；码流声明的宽高必须等于 TIFF 声明的 tile 尺寸；请求固定 `tile_index=0`、`resolution_reduction=0`（每块就是单 tile 码流），`codec = ht ? HTJ2K : JPEG2000`，`CanDecodePixels` 不满足返回 `UNSUPPORTED`。`MapTiffCompression` 的 `33005` 映射不能删。fixture 为 `tests/data/tiff_j2k.tif`（33005，12 个 64×64 tile 拼回 256×192）与 `tiff_j2k_ycbcr.tif`（33003，标签与 photometric 不一致，按 RGB 严格相等），基准 `tiff_j2k_rgb8.raw`。
- stripped TIFF 的内存金字塔在 `src/format_tiff.cpp`（`AppendSyntheticLevels` + `DecodeSyntheticTile`）：只有一个可读 IFD、非 tiled、`planar == 1`、层 0 `tiles_x == 1`、格式可输出、单条行带 ≤ `kSyntheticStripBudget`(64 MiB) 时才追加 1/2、1/4、1/8（`kSyntheticMaxShift`=3，任一边小于 `kSyntheticMinDimension`=256 就停）。层几何固定为「`tile_width` = 整幅宽、`tile_height` = 行带高 >> shift」，所以一个输出瓦片正好对应源级 `2^shift` 条行带；`DecodeSyntheticTile` 按输出行带定位源行带区间、逐条调**源级的 `DecodeTile`**（复用同一套 JPEG/J2K/未压缩 + 调色板/光度转换，不要另写解码），做 `2^shift × 2^shift` 盒式均值，右/下边缘按实际覆盖缩小除数（不补黑边、不复制边缘像素），峰值内存是「一条源行带 + 一个输出行带」。合成层**不置** `IVP_LOAD_LEVEL_NATIVE_PYRAMID` 与 `IVP_LOAD_SOURCE_NATIVE_PYRAMID`（它们不是文件里的层），`EnsureTileIndex` 对合成层直接成功、`GetTileLocation` 明确返回 “synthetic TIFF level has no file location”，`synthetic_shift`/`source_level` 字段必须保持“源级永远是真实 IFD”这一不变量，否则递归会自指。`AppendSyntheticLevels` 里读层 0 必须**按值拷贝**——`push_back` 会让 `levels_[0]` 的引用失效（已踩过：第二级读到悬空数据，64 位下表现为只生成一级且几何随机）。测试在 `tests/decode_test.cpp`：1027×1027、strip 16 行（奇数边触发右/下裁剪）验证级数 3、半级/四级几何与 `tiles_y`、半级与边缘瓦片等于 2×2 均值（容差 1，允许 16 位取整）、四级等于 4×4 均值、越界瓦片拒绝、`READ_VIEW` 四分之一视口落到 level 2；tiled 与 128² 小图必须仍是单层。
- 多页 TIFF 的页语义在 `src/format_tiff.cpp`（`ParseIfd` 的 `page_count_`/`from_sub_ifd` + `ClassifyPages`）：IFD 链上的目录是一**页**，SubIFD（tag 330）是同一页的缩小**层**，页数 > 1 时置 `IVP_LOAD_SOURCE_MULTI_PAGE`。`ClassifyPages` 只在有 WSI 标记时过滤——任一层 `ImageDescription`（tag 270，`kMaxDescriptionBytes` = 1 MiB 有界读取）含 `Aperio`/`|AppMag` 判为 SVS，含 `<OME `/`<OME>` 判为 OME-TIFF；SVS 中描述以 `label`/`macro`/`thumbnail` 开头（忽略前导空白、大小写不敏感）的页移出层表（否则极端缩小时宿主会把 387 px 的标签图当最粗层），面积最大的页**永不**过滤；OME-TIFF 中同一 `(width,height)` 只留第一页（plane 分裂），通道合并等契约有通道概念再做。没有这两个标记的普通多页 TIFF（文档扫描）**不能**过滤，每页仍是一层。测试在 `tests/decode_test.cpp`：`BuildMultiPageTiff` 写 IFD 链（偏移在载荷落位后回填），`MakeSvsTiff`（512 基线 + 256 缩小 + label + macro，断言 2 层、`MULTI_PAGE`、缩小层像素可解）、`MakeOmeTiff`（3 份 512 + 3 份 256 plane，断言 2 层）、`MakePlainMultiPageTiff`（3 页全留）。
- JPEG XL 容器在 `src/format_jpegxl.*`（`ProbeJpegXl` + `CreateJpegXlAdapter`）：`PROBE`/`OPEN` 只走 box 与 SizeHeader，**不解任何 group**。签名 box 12 字节（`00 00 00 0C 'JXL ' 0D 0A 87 0A`）或裸 codestream `FF 0A`；box 遍历按每个 box 自身长度推进（`size32==1` 读 64 位 XLBox、`size32==0` 到文件尾），长度一律先对剩余字节校验、box 数受 4096 上限，`jxlp` 按 `index & 0x7FFFFFFF` 排序拼接并要求序号从 0 连续、恰好一位带“最后一段”标记，`jxlc` 与 `jxlp` 混用直接拒绝，`jxll` 只接受 5/10。SizeHeader 严格按 18181-1 位序：位流是**字节内 LSB 优先**（先读到的位是值的最低位），因此用 `src/parser/bit_reader_lsb.h` 的 `LsbBitReader`，**不能**复用 HEVC/AV1 的 MSB `BitReader`——同一串码流按 MSB 读不会报错，会得到“看起来合理”的错误几何（40×24 读成 121×81）；`small` 形式存“尺寸/8 减一”（`(u(5)+1)*8`），一般形式是 **2 位选择器 + 9/13/18/30 位偏置值**（`u(n)+1`，不是固定 9 位），`ratio` 非 0 时宽度按固定表 `1:1/12:10/4:3/3:2/16:9/5:4/2:1` 与 `floor(height*num/den)` 导出——这四条都不能凭印象改，改错就是整幅几何错位。适配器建模为单块、无随机访问的两层（`0` 全分辨率、`1` DC 1/8，两层都带 `IVP_LOAD_LEVEL_NO_RANDOM_ACCESS`，有 DC 层时再加 `RESOLUTION_LEVELS`；`SourceFlags` 仍是 `SINGLE_BLOCK | NO_RANDOM_ACCESS`），`DecodeTile` 把 `jxlp` 各段拼成一份码流交给 `BackendSet::DecodePixels(JPEG_XL)`；超像素/码流预算返回 `OUT_OF_MEMORY`（会话层 `NEEDS_PRETILE`），无 libjxl 后端时 `UNSUPPORTED`。**ImageMetadata（位深/alpha/preview）尚未解析**，层格式暂按 `RGBA8` 声明，实际位深由后端出像素时确认。测试是 `tests/jpegxl_test.cpp`，用合成 SizeHeader 与畸形 box，不依赖 libjxl。
- D3D12 后端（`IMAGELOADER_WITH_D3D12=ON`，唯一硬件后端；D3D11 已于 N-11c 物理删除）默认**不对任何 codec 声称支持**：D3D11/D3D12/DXVA 都没有 JPEG decoder profile（JPEG 恒走 CPU）。HEVC 与 AV1 的位流解析与真实提交（`PICTURE_PARAMETERS` + `SLICE_CONTROL` 两个 `FrameArguments`，压缩数据走 `CompressedBitstream`）都已写完，是否声称由**两个独立的 per-codec 开关**决定：`IMAGELOADER_D3D12_DECODE_HEVC` 与 `IMAGELOADER_D3D12_DECODE_AV1`，都默认 OFF（各自 `PUBLIC` 定义同名宏 `=1`；只开 D3D12 不开任一开关时 `av1_dxva.cpp` 不进源列表）。UHD 630 的 D3D12 Video 已真解出 HEVC 的一帧（见 §7.2.2），但复跑确认与软件路径逐字节一致（两个几何均 `mean |delta| 0`，见 design §7.2.5），只是覆盖面还只有一台机器、一种 profile、两个小几何，且该机 `HasProfile(AV1)=0`、AV1 无硬件可验，所以两个开关保持 OFF。`tests/hevc_test.cpp` 里「谁服务了这个块」的两条断言按 `IMAGELOADER_D3D12_DECODE_HEVC` 分支（关闭：CPU 服务且不得声称；打开且有 profile：必须硬件服务且已声称；打开但无 profile：必须回退 CPU），别改回无条件。见 design §7.2.2。不要把开关默认打开，也不要把 `SupportsBytes/SupportsPixels` 提前改成 true——静默黑图和每块 `hardware_fallbacks` 都是假成功。
- D3D12 的统计口径（N-11d，design §7.2.4）：`GpuContext::AddBytes/ReleaseBytes` 在每次提交前后成对记账（输出纹理 + 回读堆 + scratch），`gpu_peak_bytes` 因此是“单次提交瞬时占用”，稳态 `Bytes()` 必须是 0——新增分配点时成对补上，别漏 `ReleaseBytes` 的提前返回分支。`GpuContext::NoteDecode()` 只在提交、回读、NV12→RGBA 与 `CropToDisplay` 全部成功后调一次（`Decodes()` 是测试与探测器证明“真解过”的唯一依据，契约里没有解码次数）；开关关闭、拒绝、裁剪越界一律不计数。`NoteWarning` 仍只用于“全 0 表面”，不判失败、不计回退。`decode_test` 的 D3D12 块打印 `d3d12 stats: decodes/warnings/peak/live` 并断言未声称时计数不动、`Bytes()==0`。
- D3D12 的常驻池（P1-4b，design §7.2.4）：`ResidentPool` 在 `decoder_d3d12.cpp` 里池化 decoder+heap 对、NV12 surface、readback 与 bitstream 缓冲、**视频解码的 allocator+list 对**，lease 在提前返回时也要还池；surface 只有回到 `COMMON`（`CopyToReadback` 末尾那道屏障）才算干净，list 只在 `Close()` 且 fence 通过后还池，中途失败就丢弃、别入池。`ID3D12VideoDecodeCommandList::Reset` 只收 allocator 一个参数（不像图形 list 还有 PSO），复用时先 `allocator->Reset()` 再 `list->Reset(allocator)`，新建的 list 必须立刻 `Close()` 否则第一次 Reset 是 `E_FAIL`。池以 `GpuContext::Generation()` 为代次，设备丢失/重建后必须整体清空；常驻账走 `AddResidentBytes/ReleaseResidentBytes`，对象被借出时立减——常驻预算只约束闲置对象，不要拿它限制单次解码；**预算是两本**（P1-4b 收口）：`IMAGELOADER_D3D12_POOL_MB`（device 本：decoder/surface/command，默认 64 MiB，0=整池关）与 `IMAGELOADER_D3D12_STAGING_MB`（staging 本：READBACK/UPLOAD 缓冲，默认 64 MiB，0=一块不留），`pool::Ledger` 里 `Kind::Buffer` 归 staging 本、其余归 device 本，两本各自淘汰（staging 按归还顺序，device 按 decoder→surface→command），**不要**再把它们塞回一个上限——4K 一次回读就 33 MB，共用上限会把 device 工作集顶到 60/64 并每块淘汰下一块要用的对象；staging 复用还带 `kStagingWasteFactor = 2` 的浪费上限（闲置缓冲须落在 `[请求, 2×请求]`），否则 1080p 请求会占住 33 MB 的 4K 回读。两本预算在 `CreateD3d12Backend` 里靠 `ResidentPool::Instance()` 先锁存、经 `GpuContext::NotePoolBudget` 上报，所以 `imageloader_decode_test` 在**没有解码能力**的机器上也会打 `d3d12 pool budgets: device … staging …`；`Trim()` 必须只数池自己的容器（`IdleDeviceBytes()`/`IdleStagingBytes()`），**不能**跟全局 `ResidentBytes()` 比——全局还含池管不动的 GPU 换算目标缓冲，4K 加上它就假性超预算、每块淘汰 surface/decoder/readback（实测 `pool+record` 2.9~3.9 ms，改成只数闲置后 0.04 ms）；拆本后 4K 的 device 工作集约 27 MB（decoder 13.4 + surface 12.4 + command 1），staging 侧另算约 33 MB；更大的瓦片（8K ≈ 240 MB / 132 MB）要么按两本分别调预算，要么接受重建。`Bytes()`/`PeakBytes()` 仍只表示在飞，别把常驻并进去（`decode_test` 的 `Bytes()==0` 与 `gpu_peak_bytes` 断言都靠这个）。量这些开销量用 `IMAGELOADER_D3D12_TRACE=1`（`StageTrace`，逐段毫秒打到 stderr，默认关）；每行是 `Lap()` 得到的本段耗时（不要按累计读），它报单块、`hevcbench` 报含冷启动的均值，且 4K 下 TRACE 自身会给均值加 6~8 ms，所以比例用 TRACE 看、均值必须关掉 TRACE 取。
- NV12→RGBA 必须与软件 HEVC 路径同源（N-11e，design §7.2.5）：`src/decode/nv12_convert.cpp` 的换算要与 `decoder_hevc_cpu.cpp` 逐字一致——`LimitedUnit((s-16)/219 或 /224，夹 0..1)` → `lround(unit*65535)` → 取高字节（`>>8`，同 `pixel_format.cpp` 的 `ToU8`），色度取最近邻 `(x>>1, y>>1)`。**不要**换回 BT.601 的整数表（`298/409/516/-100/-208`）：亮度对、饱和红蓝会差 20~40 级，N-11c 的 `mean |delta| 6.07 / worst 40` 就是它，当时误记成“色度上采样近似”。`decode_test` 用 `tests/data/hevc_still_yuv420.raw` 打包成 NV12 与该公式重算结果逐通道比对，断言 `worst == 0`，改换算就等于改这条断言。**“逐字一致”不等于“逐字照抄 double”**：当前实现是等价改写——`floor(lround(v*65535)/256) == floor(v*65535/256 + 1/512)`，`v` 存 Q32 定点，每通道一次乘法一次移位（P1-4b 后续，convert 11.9 → 2.2 ms / 1024×576，判据是全部 256³ 三元组与双精度式零差异）。再把 `lround` 换成 `(int)(x + 0.5)`、或加一个“更快”的近似表，都得先用同样的穷举差分证明零差异；`tests/nv12_test.cpp` 把软件路径三步逐字复制进测试逐像素比对库输出，是仓库内的常驻门禁。
- NV12→RGBA 的 GPU 版（design §7.2.6，`decoder_d3d12.cpp` 内嵌 `kNv12GpuShader`）：换算跑在**独立的 COMPUTE 队列**上（COPY 队列不能 `Dispatch`，视频解码列表也不能），结果写 RGBA 目标缓冲再由 COPY 回读，所以 `DecodePicture` 的回读缓冲大小随 `IMAGELOADER_D3D12_GPU_CONVERT`（默认开，`=0` 走 CPU 换算）在 `w*h*4` 与 `w*h*3/2` 之间切换。NV12 上的 SRV 必须按平面建（`R8_UNORM`/`R8G8_UNORM` + `PlaneSlice` + **`MipLevels` 显式写 1**），写 `DXGI_FORMAT_NV12` 或留 `MipLevels=0` 会 `0x887a0001` 并移除设备；`CreateCommandList` 返回的 list 是录制态，空列表要先 `Close()` 否则第一次 `Reset()` 是 `E_FAIL`。着色器里**不许用 double 或 `round()`**（FXC 把 double 的 `round()` 编成 `dtof/round_ne/ftod`），一律用 Q32 表的 `(low,high)` 32 位整数加法+进位，表由 `nv12_convert.cpp` 的 `CopyNv12Q32Tables()` 导出——改 CPU 换算就等于改 GPU 换算。等价判据是差分：全部 256³ 三元组零差异、4K 硬件瓦片在开关开/关两次运行的 FNV-1a 相同（`bd355551e739db71`）。
- 视口采样的 GPU 版（design §8.4.1，`src/decode/view_compose.*` 内嵌 `kComposeShader`）：一个 headless DIRECT 队列把"上传覆盖区域 → dispatch → 回读"串在**一次提交**里，末尾一个 fence 等待覆盖三段（探针分三次等待多付约 2 ms，别退回去）。它只声称三个核：**NEAREST**（结果是一个 texel 拷贝，逐字节等于 CPU）、**BILINEAR**（`SampleGrid` 的四抽头 alpha 加权归一秒成着色器）与 **AREA**（`SampleArea` 的双层游标盒式核：抽头范围 `floor(sx-fw/2)`..`ceil(sx+fw/2)` 按层边界 clamp、只有首/末行与首/末列算部分重叠权重、累加除 `Σ(w·a)`、**输出 alpha 是覆盖度** `Σ(w·a)/total`）。BILINEAR **不许**直接开 sampler 的线性滤波声称等价：CPU 除的是 `Σw·a`，硬件 sampler 不做这个除法，含透明像素处必然不等；必须自己算四抽头加除法，并且量化按 CPU 的两步走（先 `min(65535, floor(v*65535+0.5))`，再 `>>8`，直接 `round(v*255)` 的阈值差一丝会在插值像素上分叉）。AREA 的 `Supported` **必须镜像 CPU 的取样门**（`filter == AREA && (fw_x > 1 || fw_y > 1) && ceil(min(fw,64)) <= 32`），否则 GPU 算盒式而 CPU 落到线性核，两边分叉而不是变快；AREA 的抽头最多伸出视线 `fw/2` 却**不许**去改覆盖集合的 2 像素 margin——CPU 的 `LevelGrid` 也只用同一批 `tiles`，缺席瓦片两侧都按 0 权重掉。着色器里**不要**给采样坐标加 epsilon：探针加过 `1/1024`，在 2× 整数缩小时与 CPU 的 `floor(sx)` 差了整整一列（206 070 字节、worst 255）。atlas 是覆盖区域的矩形、无 padding（覆盖集合带 2 像素 margin，NEAREST 采样与 BILINEAR 的 ±1 抽头都离不开它；AREA 的抽头更远，但按上面的口径两侧一致），`CopyTextureRegion` 两个方向都必须显式给 `D3D12_BOX`（null 是"整个 subresource"），而且 placed footprint 的 `RowPitch` 必须是 **256 的倍数**（`D3D12_TEXTURE_DATA_PITCH_ALIGNMENT`）：宽度不是 64 的倍数时按 `width*4` 直接当 pitch 会给出非法 footprint（3×1 的层只有 12 字节一行）。单块层（PNG/JPEG/单条带 TIFF）的 `tile_width/tile_height` 是 **0**，含义是"整块即瓦片"，算覆盖区域时要按 `level.width/height` 折回来，否则矩形塌成 0 像素。根常量是 **18 dword**（`fw_x`/`fw_y` 占最后两个），改 `cbuffer Params` 时三处必须同时改：`Num32BitValues`、C++ 的 `constants[18]`、`SetComputeRoot32BitConstants(0, 18, ...)`——漏改一处是"能编过、常量错位"。这条路径**不挂** `GpuContext`：那个上下文的设备依赖 `ID3D12VideoDevice`，而"这台机器没有任何解码 profile"并不等于"没有 GPU"。判据是 `imageloader_decode_test` 里同一帧开关各渲染一次的 memcmp（三个核都要求 0 字节差；含 alpha 的放大、4×4 盒式缩小同理，断言仍留 `worst ≤ 1` 并打印实测值），改动就改这些断言。`decode_test` 还钉了两条 API 级断言：AREA 在足迹 = 1 与 > 32 抽头时必须被 `Supported` 拒（镜像 CPU 取样门），以及同一帧形状下 `WorthIt` 只认 AREA 的抽头档。≥4K 口径用 `imageloader_bench --width 3840 --height 2160 --compose 960x540,480x270,240x135,120x68`（`IMAGELOADER_BUILD_BENCH=ON`，`build-bench` 树）量，它把整幅缩到每一帧、GPU 开关各跑一次并报 CPU/GPU 与字节差；`--compose` 收逗号列表是为了把抽头锥度一次量完，≤4K 的图不进这条口径。判据读的是整帧比值（当前 1.6×，被两侧共担的解码稀释），不要拿它当采样核的比值。要判采样核是否退化，用**稳态口径** `--compose-cache --compose-reps 5`：瓦片缓存开着、丢掉一帧暖机、取多帧中位，量的是采样段（4K 1:1 BILINEAR 310–316 → 23–27 ms ≈ 12–13×，三次分别 11.5 / 12.6 / 13.6×，GPU 侧有跑间漂移；4K→960×540 的 4×4 盒 76–77 → 12.9–13.9 ms ≈ 6×，`worst 0` / 2312 字节）。1:1 那档 GPU 侧 24–27 ms 正好是 66 MB（33 MB 上传 + 33 MB 回读）/ 2.8 GB/s，说明它是搬字节的、采样几乎免费——别再往压采样核要速度。**成本按窗口算、不按图算**：`--compose-crop WxH[,WxH..]` 量的是同尺寸 1:1 窗口（居中等比裁切），1280×720 / 1920×1080 / 2560×1440 / 3840×2160 的 GPU 稳态是 4.4 / 8.1 / 13.2 / 23.4 ms，拟合 `t ≈ 2 × 帧字节 / 2.8 GB/s + 1.7 ms`；§15 的 16 ms 预算 ≤1440p 窗口达标，只有 4K 窗口差在带宽线上。着色器里的坐标一律是**层坐标**，`region_x/region_y` 只在 `Tap()` 和"落在 texel 中心"那条拷贝分支里减一次——`Compose` 若先把 `rect` 减成区域局部再交过去，原点会被减两遍，裁切视图左边 `region_x` 个 texel 变透明黑、其余整体右移（整幅视图 `region_x == 0` 和小窗走 CPU，都不会暴露）。bench 的合成图样是 `x/y` 各按 256 取模（周期 256），所以整瓦片数的位移 memcmp 也看不出来——`--compose-crop` 的固定项要选原点不落在瓦片整数倍上的尺寸（1920×1080 的原点 960、距边界 192 才抓得住），帧不一致时打 `diff:` 行并可 `--compose-dump DIR` 落裸帧。想直接看两段的占比，读 `IvpLoadViewInfo.decode_us`（bench 会在 `split:` 行打印）：4K 冷帧 decoded 65.7 ms 两侧相同，稳态 0.1–0.7 ms。
- D3D12 的 HEVC 参数集不走 bitstream：HEVC 的参数集由 `DXVA_PicParams_HEVC`（`PICTURE_PARAMETERS`）携带，bitstream 只放 slice，每条前置 **3 字节**起始码、`DXVA_Slice_HEVC_Short.SliceBytesInBuffer` 计入起始码（与 FFmpeg 的 d3d12va 一致）。旧结论“把 VPS/SPS/PPS 塞进 `BITSTREAM` 才能避免 `E_INVALIDARG`”**实测不成立**，别照着改回去。带 `scaling_list_enabled_flag` 的流因缺 `DXVA_Qmatrix_HEVC` 直接拒绝。`PrepareHevc` 还有一道 NV12 门：`DXVA_PicParams_HEVC` 的 `bit_depth_*_minus8 != 0` 或 `chroma_format_idc != 1` 一律 `UNSUPPORTED`——驱动不会失败，它会把 10-bit/4:2:2/4:4:4 解进 NV12 交回错图（实测 `mean |delta|` 66~88、`gpu warnings` 仍是 0），别把这层门去掉；`hevc_test::TestNonNv12FormatsStayOnTheCpu` 钉着它（10-bit / 12-bit / 4:2:2 三条夹具，几何与位深从 SPS 读）。回读像素全 0 只记 `GpuContext::NoteWarning`（`WarningCount/LastWarning`），**不**判失败、不计回退——这是用户明确的口径，别改成失败。
- AV1：`src/parser/av1_parser.*` 已落地并有单测 `imageloader_av1_test`（夹具 `tests/data/av1_profile0.obu`，libaom 编的 256×144 Profile 0 静帧；`avif_still.avif` 的 mdat 也直接进解析器）：OBU 走查（LEB128 size、forbidden/extension 位、`OBU_FRAME` 内联 tile group）、序列头（reduced 与非 reduced 两条路径，timing_info/frame_id_numbers 拒绝）、KEY 帧帧头（`show_existing_frame`/非 KEY/`show_frame=0`/superres/film grain apply 一律拒绝）、tiling（uniform 与非 uniform，含 `ReadUniform` 截断二进制码）、cdef/restoration/tx_mode/reduced_tx_set 与 tile group 的逐 tile 边界（最后一 tile 取剩余字节）。`src/decode/av1_dxva.*` 负责填 `DXVA_PicParams_AV1`/`DXVA_Tile_AV1`：只认 profile 0 + 8-bit + 4:2:0 + 非 mono + 偶数尺寸 + tile 数 ≤ 64（10-bit/P010 本轮不做），`tiles.widths/heights` 填 **SB 数**不是 minus1、`coding.reference_frame_update=1`、`qm=0xFF`、无 loop filter 时 `log2_restoration_unit_size=8`、`anchor_frame=0xFF`、`loop_filter.frame_restoration_type` 按 MS 文档与 AV1 规范同值直接填（不做 ffmpeg 那种“重映射”）。AV1 的 CPU 解码由 `src/decode/decoder_dav1d.*` 提供（见下）。
- D3D12 提交与回读（`src/decode/decoder_d3d12.*`）：`ID3D12VideoDevice` 只有 `CreateVideoDecoder/CreateVideoDecoderHeap/CreateVideoProcessor/CheckFeatureSupport`，视频命令列表必须走 `ID3D12Device::CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, allocator, nullptr, IID, void**)`，且返回的 list 已处于录制态（再 `Reset` 会 `E_FAIL`）；视频命令列表**不能** `CopyTextureRegion`，回读要另开 `D3D12_COMMAND_LIST_TYPE_COPY` 图形命令列表 + COPY 队列。`READBACK` 堆资源初始状态必须是 `COPY_DEST`、`UPLOAD` 用 `GENERIC_READ`，否则 `CreateCommittedResource` 直接 `0x80070057`。**NV12 回读必须按 plane 走**：用 `D3D12_FEATURE_FORMAT_INFO` 拿 `PlaneCount`（NV12 = 2），`GetCopyableFootprints(..., 0, plane_count, ...)` 取每 plane 一个 footprint，`CopyTextureRegion` 逐 plane 一次、源 `SubresourceIndex` = plane 序号，再把两个 footprint 各自的 `Offset`/`RowPitch` 交给 `nv12_convert`。只取一个 footprint 时只会拷到 Y 平面，色度读到全 0 → 整幅偏绿而 Y 内容正常（N-11c 踩过这个坑）。设备被移除（`GetDeviceRemovedReason` 失败）时释放并允许下次重建，创建失败则在同进程内不再重试。`decode_test` 在 `IMAGELOADER_HAS_D3D12` 下只断言“探测自洽 + 不声称 + 直调返回 `UNSUPPORTED`”，不假设这台机器一定有 D3D12 Video。
- HEVC 的软件兜底是 `src/decode/decoder_hevc_cpu.*`（libde265 子模块，`Kind()=CPU`，只声称 HEVC）：它是 HEVC 唯一可用的解码路径，任何改动都要让 `imageloader_hevc_test` 继续与 ffmpeg 的重建一致（当前通道平均偏差 0.18、最大 1）。裸 `.265/.hevc`（Annex B）单图由 `src/format_hevc.*` 接入（`PROBE`/`OPEN` 只在 1 MiB 有界前缀里读 SPS，像素经 `BackendSet::DecodePixels(HEVC)`）；SPS/PPS 解析在无 DXVA 依赖、始终编译的 `src/parser/hevc_headers.*`，不要让不依赖硬件的代码重新包含 `hevc_parser.h`。`third_party/libde265` 是上游代码，只钉版本、不改进子模块；它的告警在 CMake 目标上用 `/w` 关掉。libde265 为 LGPL-3.0 静态链入，发布需按 LGPL 给出可替换途径（P3 的 LICENSE 汇总）。
- AV1 的软件兜底是 `src/decode/decoder_dav1d.*`（dav1d 子模块 + `scripts/build_dav1d.cmake` 生成的静态库，`Kind()=CPU`，只声称 AV1，`Av1SoftwareDecoderAvailable()` 反映是否编译进来）：每次解码新建 context，支持 4:0:0/4:2:0/4:2:2/4:4:4 与 8/10/12 bit，输出 RGBA8/RGBA16；色彩矩阵支持 BT.601/BT.709/BT.2020-NCL/identity，limited/full range 区分换算；**未标注矩阵时按 BT.601**（匹配 ffmpeg/常见未标记静图）。`third_party/dav1d` 只钉版本、不改子模块；未找到 dav1d 时 CMake 只告警，AVIF 明确返回 `UNSUPPORTED`，不留半链接。
- JPEG XL 的像素解码是 `src/decode/decoder_libjxl.*`（libjxl 子模块 `third_party/libjxl`，pin `v0.11.1`，直接引用上游、不 fork，`Kind()=CPU`，只声称 `JPEG_XL`，`JpegXlSoftwareDecoderAvailable()` 反映是否编译进来）：一次解码整条码流、一个帧，`JxlThreadParallelRunner` 走默认线程数，输出恒为交错 RGBA（`target_format` 只决定 `JXL_TYPE_UINT8/UINT16`），`UnpremultiplyAlpha=TRUE`、`KeepOrientation=FALSE`（`irot`/`imir` 后出正立帧）。**不接 CMS**：色彩留在码流自己的编码里，与 JP2/HEVC 路径一致；没有 CMS 时 libjxl 自己会把 XYB 无损/有损帧渲染成 sRGB，故意不调 `JxlDecoderSetOutputColorProfile`（不设 CMS 时它只对 XYB 生效，对非 XYB 是空操作，还会让调用方误以为做了色彩转换）。`have_animation` 返回 `UNSUPPORTED`；`resolution_reduction` 只接受 `0` 与 `kJpegXlDcReduction`（3 = DC 1/8），其余返回 `UNSUPPORTED`（除 DC 外没有更低分辨率层，不要静默返回整帧），几何与 SizeHeader 不一致返回 `PLUGIN_ERROR`，超 `kDefaultMaxTilePixels` 四倍弹性预算返回 `OUT_OF_MEMORY`。CMake 用 `add_subdirectory` + 强制 `BUILD_SHARED_LIBS=OFF`，只链 `jxl_dec`/`jxl_threads`（测试另链 `jxl_enc`），关 tools/viewers/examples/benchmark/manpages/doxygen/JNI/sjpeg/OpenEXR/JPEGLI/TRANSCODE_JPEG，`JPEGXL_ENABLE_SKCMS=ON`；**嵌套 brotli/highway/skcms 缺失时 configure 会失败**，所以顶层 CMake 先检查再决定是否 `add_subdirectory`，缺了就只告警、JPEG XL 明确 `UNSUPPORTED`。测试没有外部 `.jxl` 夹具：`tests/jpegxl_test.cpp` 用同一个库的编码器生成无损码流再解回来逐字节比对，因此不需要 `cjxl`，也不需要下载测试图。
- HEIF/AVIF 容器在 `src/format_isobmff.*`：`PROBE`/`OPEN` 只解析 ISOBMFF（`ftyp`/`meta`/`iinf`/`iloc`/`iref`/`iprp`/`idat`/`mdat`），不解像素；支持非 grid 单帧、grid（cell 映射为 level tile，边缘按输出尺寸裁剪）、`auxl` alpha 合并、`iloc` v0/v1、`hvcC`/`av1C`。`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、序列/动图、非 alpha/缺失/重复辅助项、grid 载荷尾随字节与尺寸不匹配必须明确拒绝；`thmb` 已当预览层接入（level 1、`NO_RANDOM_ACCESS | PREVIEW_AVAILABLE`、源标志 `NATIVE_PYRAMID | PREVIEW_AVAILABLE`；缩略项解不出、不小于主图或宽高比偏差超 2% 就跳过，不判坏文件）。所有 box 偏移/长度在分配前做 64 位溢出与文件边界校验。测试 fixture 为 `tests/data/avif_still.avif`、`tests/data/avif_grid_alpha.avif`，以及复用 `hevc_still.265` 构造的 HEIF。
- 后端可用性走 `IDecodeBackend::Available()`：`BackendSet::Ordered()` 排序前剔除不可用后端，`HasAcceleratedCodec(codec)` 供 INFO 按本源各层 codec 判定 `IVP_LOAD_CAP_HARDWARE_DECODE`，`CanDecodePixels(codec)` 供单块适配器在 `OPEN` 前判断本构建是否有可用像素后端；新增后端要同时实现这些，不要绕过它们直接置能力位。
- 畸形容器必须被有界拒绝，而不是先分配再失败：`FileReader::ReadVector` 先校验 `offset/size` 再 `resize`；TIFF 的目录链/SubIFD 用 visited 集合与 `depth < 8` 限深，`tiles_x*tiles_y*planes` 受 `kMaxIndexEntries` 约束，标签读取受 `kMaxTagBytes`、瓦片载荷受 `kMaxCompressedTileBytes`/`kMaxTilePayloadBytes` 约束。新增解析路径时沿用这些上限，不要在 `resize`/`assign` 之后再校验长度。
- 契约头由 SDK 发布（`third_party/image-plugin-sdk/include/imageloader/loader_contract.h`，pin 在 `sdk-v1.5.0` 之后的主线 `feb2480`——**尚未打 tag**，当前 `IVP_LOAD_CONTRACT_VERSION` **4**）；本仓库不持有副本，也不得再建 `include/imageloader/`。契约需要改字段时，先在 SDK 侧追加并升 `IVP_LOAD_CONTRACT_VERSION`，本仓库只跟着升 pin。契约 4 只把 `IvpLoadViewInfo` 原先的 `reserved` dword 定成 `decode_us`（取瓦片阶段的墙钟耗时，`elapsed_us - decode_us` 即采样+装配），结构体仍是 56 字节，所以宿主侧旧二进制读到的还是 0、不需要改代码。填写口径：`decode_us` 必须量**整个取瓦片阶段**（缓存查找 + 并行读取解码，墙上时间而非线程时间之和），并在 `decode_us > elapsed_us` 时钳到 `elapsed_us`，否则宿主会算出负的采样时间。
- 许可证策略待定，当前构建不含许可门禁（与 imagegl-plugin 的 licchk 门禁不同，不要假设存在）；`third_party/stb` 随附 stb 许可证。

## 目录速览

当前实际内容：

```text
AGENTS.md                        本文件
README.md                        能力边界、opcode 表、格式矩阵、构建与路线图
docs/design.md                   契约、数据模型、解码/视口管线、安全与分期
CMakeLists.txt                   插件库 imageloader_plugin + 测试/基准目标
src/loader_plugin_entry.cpp      ivPluginGetApiV1 + 握手 + opcode 路由
src/loader_session.h/.cpp        实例、句柄表、各操作的接入点
src/loader_contract_names.h/.cpp opcode/config 名称（error_text 与测试共用）
src/source.h/.cpp                容器识别、索引、按句柄共享、缓存与统计
src/format_tiff.h/.cpp           TIFF/BigTIFF IFD/SubIFD 与块定位（不含熵解码；内嵌 J2K/HTJ2K 见 `DecodeJpeg2000Tile`）
src/format_single.h/.cpp         单块 JPEG/PNG 头解析
src/format_hevc.h/.cpp           裸 HEVC（Annex B）单图适配与有界头 SPS 探测
src/format_isobmff.h/.cpp        AVIF/HEIF ISOBMFF、grid/alpha item 与 `thmb` 预览层
src/format_jpeg2000.h/.cpp       JP2/J2K/JPH box、SIZ/COD 与 SOT tile-part 索引（J2K 像素经 OpenJPEG、HT 像素经 OpenJPH 后端）
src/format_jpegxl.h/.cpp         JPEG XL 容器 box 与 SizeHeader 探测、单块两层适配（全分辨率 + DC 1/8，像素走 libjxl 后端）
src/format_dicom.h/.cpp          DICOM WSI（Part 10）解析、帧→瓦片映射与原生/封装帧解码（TILED_FULL/SPARSE）
src/gpu_context.h/.cpp           D3D12 无界面设备、adapter/profile 探测、逐块 decode support、GPU 字节计账（仅 IMAGELOADER_WITH_D3D12=ON 编译）
src/view_renderer.h/.cpp         选层、覆盖计算、采样/缩放、视口输出
src/tile_cache.h/.cpp            CPU 瓦片 LRU 与统计
src/thread_pool.h/.cpp           解码、预取与拷贝调度
src/pixel_format.h/.cpp          格式/通道序/预乘与像素读写
src/decode/                      解码后端与后端注册（`src`、`src/decode`、`src/parser` 都在 include 路径上，包含语句保持平铺写法）
src/decode/decoder_backend.h       解码后端接口（DecodeBytes / DecodePixels）
src/decode/backend_select.h/.cpp   BackendSet：注册、首选排序、逐候选尝试与回退计数
src/decode/decoder_cpu.h/.cpp      CPU 后端：none/PackBits/LZW/Deflate 与 JPEG(+JPEGTables)
src/decode/decoder_hevc_cpu.h/.cpp HEVC 软件解码后端（libde265，Kind=CPU，只声称 HEVC；未编译进 libde265 时自身置空）
src/decode/decoder_dav1d.h/.cpp    AV1 软件解码后端（dav1d，Kind=CPU，只声称 AV1；未编译进 dav1d 时自身置空）
src/decode/decoder_openjpeg.h/.cpp JPEG 2000 软件解码后端（OpenJPEG，Kind=CPU，只声称 JPEG2000；单 tile + DWT 层 + 色彩/调色板 + decode area；未编译进 OpenJPEG 时自身置空）
src/decode/decoder_openjph.h/.cpp  HTJ2K 软件解码后端（OpenJPH，Kind=CPU，只声称 HTJ2K；整层解码，tile 由适配器裁剪；未编译进 OpenJPH 时自身置空）
src/decode/decoder_d3d12.h/.cpp    D3D12 硬件后端（Kind=HARDWARE；decoder/heap/视频命令列表/围栏/按 plane 回读完整，按 per-codec 开关决定是否声称，默认不声称，见 P1-2 红线）
src/decode/av1_dxva.h/.cpp         DXVA_PicParams_AV1/DXVA_Tile_AV1 填充（仅 D3D12 构建编译）
src/decode/decoder_d3d12.h/.cpp    D3D12 Video 接缝（Kind=HARDWARE；设备/`ID3D12VideoDevice`/profile 枚举/逐块 decode support，不声称任何 codec，`ProbeD3d12` 输出纯整数探测结果）
src/decode/decoder_tiff_codecs.cpp TIFF 压缩块解码原语
src/decode/decoder_stb.cpp         stb 单块 JPEG/PNG 解码
src/parser/                        HEVC 位流解析（与解码后端分开：不依赖 D3D 的头解析始终编译）
src/parser/bit_reader.h/.cpp          MSB-first 位读取、NAL 切分（Annex B / 长度前缀）、防竞争字节还原
src/parser/bit_reader_lsb.h          LSB-first 位读取（JPEG XL 专用，API 与 MSB 版同形）
src/parser/hevc_headers.h/.cpp        HEVC NAL/SPS/PPS 解析（不依赖 DXVA，始终编译）
src/parser/hevc_parser.h/.cpp         HEVC 访问单元解析与 DXVA_PicParams_HEVC 填充（仅 D3D12 构建编译；参数集只进 PICTURE_PARAMETERS，不进 BITSTREAM）
src/parser/av1_parser.h/.cpp          AV1 OBU/序列头/帧头/tile group 解析（仅 D3D12 构建编译，`imageloader_av1_test` 覆盖）
tests/contract_test.cpp           opcode 编号与契约版本一致性（headless）
tests/decode_test.cpp            TIFF/PNG/JPEG/HEVC/视口/采样 fixture
tests/hevc_test.cpp              HEVC 软解与 ffmpeg 重建基准的逐通道比对（仅 libde265 构建）
tests/isobmff_test.cpp           AVIF/HEIF probe/open/解码、alpha、`thmb` 预览层与畸形输入测试
tests/jpeg2000_test.cpp          JP2/J2K 头部、DWT 层映射、单 tile 像素解码、HTJ2K 整层裁剪、TIFF 内嵌 J2K 与畸形码流测试
tests/jpegxl_test.cpp             JPEG XL 签名/box 遍历、SizeHeader（small/一般/aspect-ratio）、真实码流位序黄金向量、畸形 box，以及 libjxl 编码→解码往返像素测试
tests/data/j2k_still.jp2         256x192 / tile 64 JP2 fixture（ffmpeg jpeg2000 编码）
tests/data/j2k_raw.j2k           同一画面的裸 codestream fixture
tests/data/j2k_rgb16.jp2         128x96 / tile 32 / 16bit JP2 fixture
tests/data/j2k_rgb16_rgb48.raw   同一 16bit 图的 ffmpeg rgb48be 解码结果（比对基准）
tests/data/j2k_ht.jph            HTJ2K 可逆码流 fixture（ojph_compress，6 级分解 / 64x64 tile）
tests/data/j2k_ht_rgb8.raw       同一 HTJ2K 画面的 RGB8 参考
tests/data/tiff_j2k.tif          内嵌 JP2 的 tiled TIFF fixture（Compression=33005，256x192 / 12 个 64x64 tile）
tests/data/tiff_j2k_ycbcr.tif    内嵌 JP2 的 tiled TIFF fixture（Compression=33003，photometric 是 RGB，按 RGB 解并严格相等）
tests/data/tiff_j2k_rgb8.raw     同一 TIFF 画面的 RGB8 参考
tests/data/hevc_still.265         128x72 HEVC 静帧 fixture（libx265 编码）
tests/data/hevc_still_yuv420.raw  同一静帧的 ffmpeg 解码结果（planar 4:2:0，作为基准）
tests/data/avif_still.avif        ffmpeg/libaom 生成的 64x48 AVIF 静图 fixture
tests/data/avif_grid_alpha.avif   2x2 AVIF grid + alpha grid fixture
tests/bench_view.cpp             大图视口基准（IMAGELOADER_BUILD_BENCH=ON）
tests/bench_hardware.cpp         硬件块基准 fresh/warm/borrow（IMAGELOADER_BUILD_HW_BENCH=ON 且 D3D12）
cmake/aarch64-linux-gnu.cmake    Linux arm64 交叉工具链
scripts/build_windows.cmd        Visual Studio 2022 本地构建
scripts/build_dav1d.cmake        dav1d 静态库构建入口（`cmake -P`，内部驱动 meson + ninja；AVIF/AV1 需要）
.github/workflows/ci.yml         三平台编译门禁 + 测试
third_party/image-plugin-sdk     SDK 子模块（pin `feb2480`，sdk-v1.5.0 之后的主线、未打 tag；契约头 include/imageloader/loader_contract.h 在这里）
third_party/libde265             HEVC 软件解码子模块（pin v1.1.3）
third_party/dav1d                AV1 软件解码子模块（pin 1.5.5）
third_party/openjpeg             JPEG 2000 软件解码子模块（pin v2.5.3，直接引用上游 uclouvain/openjpeg）
third_party/openjph              HTJ2K 软件解码子模块（pin 0.33.0，直接引用上游 aous72/OpenJPH）
third_party/libjxl               JPEG XL 软件解码子模块（pin v0.11.1，直接引用上游 libjxl/libjxl；嵌套 brotli/highway/skcms 必须一起初始化）
third_party/zlib                  zlib 子模块（pin v1.3.1，直接引用上游 madler/zlib；系统无 zlib 时供 TIFF Deflate）
```

按 `docs/design.md` 第 17 节规划、尚未实现的源文件（解码后端加入 `src/decode/`，容器与视口加入 `src/`；两处 glob 都是 `CONFIGURE_DEPENDS`，会自动收进构建）：

```text
src/decode/decoder_libjxl.cpp/.h    JPEG XL CPU 后端（libjxl 整帧解码，色彩不转 CMS；容器与 SizeHeader 在 `src/format_jpegxl.*`）
src/decode/decoder_hevc.cpp/.h      HEVC CPU/系统后端（按许可策略可选）
src/decode/decoder_nv.cpp/.h        NVDEC/NVJPEG 可选后端
shaders/                            视口采样、缩放、YUV→RGB、格式转换
```

D3D12 的设备、逐块判定与提交链已经落地（`src/gpu_context.*`、`src/decode/decoder_d3d12.*`）；HEVC 与 AV1（`src/parser/hevc_parser.*`、`src/parser/av1_parser.*`、`src/decode/av1_dxva.*`）的位流解析与 `DecodePixels` 提交都已写完，但默认不声称能力、由 `IMAGELOADER_D3D12_DECODE_HEVC`/`IMAGELOADER_D3D12_DECODE_AV1` 两个开关分别决定（见上）。NVDEC/NVJPEG 才是 P1-2 剩下的部分。AV1 软件解码（dav1d）与 HEIF/AVIF 容器已落地。

## 架构与契约约束

### 运行模型

- 导出符号只能是 `ivPluginGetApiV1`；不新增导出符号，不改 `IVP_PLUGIN_ABI_VERSION`。
- 宿主缓冲只在单次调用期间有效；插件不得跨调用持有宿主内存。
- 同一实例内调用可被串行化，瓦片并行必须由插件内部线程池提供。
- 插件在沙箱内使用自己的无界面 GPU 设备，不依赖宿主的图形上下文。
- GPU 纹理不跨进程共享；硬件解码 surface 在插件内完成采样、合成与格式转换，最终视口一次性回读共享内存。

### vendor opcode 与配置

| opcode | 名称 | 用途 |
| --- | --- | --- |
| `0x10001` | `IVP_LOAD_PROBE` | 只读头/索引，返回层、瓦片、codec 描述 |
| `0x10002` | `IVP_LOAD_OPEN` | 打开数据源，返回句柄与后端状态 |
| `0x10003` | `IVP_LOAD_INFO` | 查询能力、硬件后端、统计与缓存 |
| `0x10004` | `IVP_LOAD_READ_TILE` | 原始瓦片；测试/回退用，保留 |
| `0x10005` | `IVP_LOAD_PREFETCH` | 预取提示，不返回像素 |
| `0x10006` | `IVP_LOAD_CLOSE` | 释放句柄、GPU 资源与缓存 |
| `0x10007` | `IVP_LOAD_READ_VIEW` | 选层、采样、缩放，返回单张目标尺寸视口图 |

- vendor opcode 位于 `IVP_OP_VENDOR_BASE`（`0x10000`）之上，握手只置 `IVP_CAP_VENDOR`；具体能力由 `LOAD_INFO` 的 `contract_version` 与能力位描述。
- 配置块走 `IVP_CONFIG_VENDOR_BASE + n`；`READ_VIEW` 使用 `IVP_CONFIG_VENDOR_BASE + 7`。
- `contract_version` 本方案为 3（SDK 1.4.0）；只追加字段与 opcode，不重定义已发布的编号。
- 所有结构体为 POD、固定宽度整数、首字段 `struct_size`、只追加字段。
- 路径不上 config：路径以 `IVP_ROLE_INPUT` 缓冲传入，UTF-8，`desc.size` 不含结尾 `\0`。

### 解码与视口管线红线

- `PROBE` 只读文件头/索引：禁止解码像素、禁止初始化 GPU。
- `OPEN` 延迟初始化解码后端；不要预读整个文件或一次性解析全部瓦片表。
- 正常查看走 `READ_VIEW`，不要用宿主传输源分辨率瓦片再缩放的旧模式。
- 硬件路径逐块可判定、逐块可回退 CPU；运行期探测能力，不按 codec 名称静态假定。
- `READ_VIEW` 输出必须正好是目标尺寸视口像素；边缘瓦片按真实宽高，不补黑边。
- 不静默整幅解码无原生随机访问的大图；超预算用 `APPROXIMATE` / `NEEDS_PRETILE` 明确回报。
- 插件不写盘、不向宿主暴露文件句柄；当前不持久化自建金字塔。
- 不可信输入：偏移/长度做 64 位溢出与边界检查，网格/像素数/预算有上限，解码 surface 有界，禁止无上限重试或排队。

### 格式与后端要点

- 解码接缝在 `src/decode/decoder_backend.h` 的 `IDecodeBackend`：`DecodeBytes` 吃压缩字节流（none/PackBits/LZW/Deflate），`DecodePixels` 直接产像素（JPEG + `JPEGTables`、HEVC、AV1、JPEG 2000 的单 tile、HTJ2K 的整层）。`FormatAdapter` 只负责定位压缩块与 predictor/planar 交织，不再直接调解码器；新后端在 `BackendSet` 注册即可，CPU 恒为最后兜底。
- `TiffAdapter` 非拥有式借用 `BackendSet*`（由 `Source` 持有并保证更长生命周期）；`Source::Stats().hardware_fallbacks` 取自 `BackendSet::Fallbacks()`，只有「非 CPU 后端声称支持却失败」才计数。
- Windows 首版：D3D12 Video（唯一硬件后端）、可选 NVDEC/NVJPEG；JPEG baseline 是主硬件路径。
- BigTIFF：解析 IFD/SubIFD、tile 偏移/长度、Predictor、PlanarConfiguration、JPEGTables；tile 是原生随机访问单位。
- JPEG 2000 / HTJ2K：JP2/J2K/JPH 解析 + codestream tile/resolution level；CPU 用 OpenJPEG（已接，单 tile + resolution factor，按 tile 读字节）与 OpenJPH（已接，只声称 HTJ2K，无 tile 选择，整层解码后由适配器裁剪）；TIFF 内嵌 J2K/HTJ2K（33004/33005/34712）已接，靠 `LocateJpeg2000Payload` 从“每 tile 一份完整 JP2”里提出 `jp2c` 码流；`colr`/`cdef`/`pclr`/`cmap` 色彩与调色板处理、sYCC（含 33003）与 `DecodeRegion` → `opj_set_decode_area` 视口裁剪已接，ICC（`colr` method 2）未接。
- JPEG XL：libjxl 公共 API 是顺序解码，无通用精确 ROI；用 preview/DC/渐进出图，预算内整帧缓存/内存金字塔，超预算需预处理；group-selective 列为 v0.5 评估。
- AVIF/HEIF：ISOBMFF 解析 `meta`/`iloc`/`iref`/`iprp`；只有 grid 的 cell 是独立可随机访问帧；非 grid 整帧受预算限制。`src/format_isobmff.*` 已接入 `source.cpp`（`PROBE`/`OPEN` 不解像素），grid cell 映射到 level tile，支持 `auxl` alpha；AV1 走 dav1d、HEVC 走 libde265。`clap`/`irot`/`imir`、受保护 item、`construction_method=2`、序列/动图、非 alpha 辅助项首版明确拒绝；`thmb` 已当预览层（level 1，缩小视口选它）。HEVC 专利策略仍需在发布前确认。
- DICOM WSI：`src/format_dicom.*` 认 128 字节 preamble + `DICM`（`Source::Open` 头部探针相应从 16 字节扩到 132 字节）。**一个文件 = 一层**：契约 `OPEN` 只有单路径，金字塔每层各自一个文件，聚合多文件不在适配器职责内。帧→瓦片靠 `(5200,9230)` → `(0048,021A)` → `(0048,021E)/(0048,021F)`：`TILED_FULL` 行主序直映射，`TILED_SPARSE` 反查坐标（缺帧 tile `size == 0`，`DecodeTile` 补 0）。传输语法只放开隐式 LE（`1.2.840.10008.1.2`）、显式 LE（`.1.2.1`）、JPEG baseline（`.4.50`）、JPEG 2000（`.4.90/.4.91`）、HTJ2K（`.4.201/.4.202/.4.203`）；BE/Deflated/RLE/JPEG lossless·extended/JPEG-LS/多分量一律带 UID 拒绝。未压缩帧按 `Rows/Columns/SamplesPerPixel/BitsAllocated` 直读（8 位 `×257` 展宽到 16 位通道，16 位左对齐透传，不按 `BitsStored` 右移），光度解释 `MONOCHROME2`/`RGB` 直读，`YBR_FULL`（4:4:4）与 `YBR_FULL_422`（4:2:2，一行是 `Y1 Y2 Cb Cr`，两个像素共享一组色度、行宽按 2 样本/像素算、`Columns` 必须为偶数）在 `DecodeNativeFrame` 里按全范围 BT.601 整数矩阵转成 RGB；`YBR_RCT`/`YBR_ICT` 只认封装帧（那是码流自身的变换），未压缩时报不支持。封装帧走同一 `DecodeBlockRequest` 接缝，但**必须 `tile_index = kWholeImageTile`**（一帧是整幅图，可能内含多 tile；写 `0` 会让 OpenJPEG 走 `opj_get_decoded_tile` 只解出左上角），边缘瓦片按真实宽高 `memcpy` 裁剪。容器报 `IVP_LOAD_CONTAINER_UNKNOWN`（契约无 DICOM 常量，与裸 HEVC 同先例），`SourceFlags()` 返 0，不冒充原生金字塔。序列/元素/帧数与单帧字节都有上限（`kMaxSequenceDepth`、`kMaxFrames`、`kMaxFrameBytes`），未定义长度 item 直接拒绝。测试在 `tests/dicom_test.cpp`（自建 Part 10 生成器：`TILED_FULL` 未压缩、`TILED_SPARSE` 缺帧补黑、`YBR_FULL` 4:4:4 与 `YBR_FULL_422` 4:2:2 逐像素对浮点 BT.601 期望值、HTJ2K 逐像素对 `j2k_ht_rgb8.raw`、JP2 几何、九类拒绝），`AppendPixelData` 必须用 12 字节长 VR 头写 `(7FE0,0010)` —— 6 帧 64×64×3 就超过 16 位长度上限。
- 第三方解码库按阶段用 CMake 选项启用；未启用格式要明确回报不支持，不留半链接状态。

## 代码约定（进入实现阶段后适用）

沿用 ImageViewer 的 C++ 风格，除非 `docs/design.md` 已有更具体规定：

- C++17、CMake ≥ 3.16；MSVC 全局静态 CRT `/MT`（Release）/`/MTd`（Debug），不要按 target 覆盖 `CMAKE_MSVC_RUNTIME_LIBRARY`；全局 `/utf-8`、`/W3`。
- 命名空间、类型、函数 PascalCase；变量 camelCase；缩写词全大写（`YUV`/`RGB`/`GPU`/`SDK`）。
- 类/结构体私有成员 `camelCase_`（尾下划线，不用 `m_`）；聚合结构体公开成员纯 camelCase。
- 编译期/静态常量 `kPascalCase`；全局变量 `g_` 前缀；宏 SCREAMING_SNAKE。
- C ABI 的类型/枚举/字段使用 SDK 与设计文档规定的 `Ivp*` / `IVP_*` 命名，不要改 SDK 类型名或字段布局。
- 头文件 include guard 与文件名一致；头文件内禁止 `using namespace std;`。
- 源码与文档统一 UTF-8；注释解释「为什么」而不是复述代码。
- 禁止修改第三方代码或子模块；`third_party/image-plugin-sdk` 只包含 SDK `include/`，不复制、不改写契约头。
- 错误文本需可定位到句柄/层/块/`view_id`，长度受 `IVP_MAX_ERROR_TEXT`（256 B）限制，不泄漏密钥或本地路径。
- 不写死性能/硬件支持结论；以运行期能力探测和实测为准。

## 构建与验证

### 当前阶段（契约骨架）

```powershell
# 首次构建 AVIF/AV1 前生成 dav1d 静态库（默认输出 build-dav1d\prefix）
cmake -P scripts\build_dav1d.cmake
# 等价：配置时加 -DIMAGELOADER_BUILD_DAV1D=ON，由主工程在 configure 阶段补建

# 配置 + 构建 + 契约测试（Windows）
scripts\build_windows.cmd -Arch x64 -Tests

# 或手动
cmake -S . -B build-win-x64 -G "Visual Studio 17 2022" -A x64 -DIMAGELOADER_BUILD_TESTS=ON
cmake --build build-win-x64 --config Release --parallel
.\build-win-x64\Release\imageloader_contract_test.exe
```

通过标准：产出 `imageloader_plugin.dll`、导出表只有 `ivPluginGetApiV1`、契约测试打印 `imageloader contract test: OK`，且 libde265/dav1d/OpenJPEG/OpenJPH/libjxl 可用时 `ctest` 六项（contract/decode/hevc/isobmff/jpeg2000/jpegxl）全过。

硬件后端只有 D3D12 一条（默认关）：

```powershell
# D3D12 硬件后端（decode_test 多一段 ProbeD3d12 与“不声称 codec”的断言）
cmake -S . -B build-d3d12 -G "Visual Studio 17 2022" -A x64 -DIMAGELOADER_BUILD_TESTS=ON -DIMAGELOADER_WITH_D3D12=ON
cmake --build build-d3d12 --config Release --parallel
ctest --test-dir build-d3d12 -C Release --output-on-failure
```

`-DIMAGELOADER_WITH_D3D12=ON` 只影响 Windows 构建；非 Windows 平台配置它会 `FATAL_ERROR`。`decoder_d3d12.cpp` 只随该选项编译，`/W3 /WX` 下零告警。

硬件能力声称要单独开闸，且每个 codec 各一个开关（都默认 `OFF`，缺 `IMAGELOADER_WITH_D3D12` 时各自 `FATAL_ERROR`）：

```powershell
# 只在本机确认能真解出一帧时才打开，交付构建保持 OFF
cmake -S . -B build-d3d12 -G "Visual Studio 17 2022" -A x64 -DIMAGELOADER_WITH_D3D12=ON `
  -DIMAGELOADER_D3D12_DECODE_HEVC=ON -DIMAGELOADER_D3D12_DECODE_AV1=ON
```

`imageloader_av1_test` 无条件构建（不依赖 D3D12），它钉住 `av1_parser` 的字段级取值。

改动后同时确认只动本仓库、未夹带生成物：

```bash
git -C imageloader diff --check
git -C imageloader status --short
git -C imageloader diff --stat
```

### 实现阶段（后续）

遵循设计约束：

- SDK 子模块未检出时在 configure 阶段 `FATAL_ERROR` 提示 `git submodule update --init --recursive`，不要留到链接期（已实现）。
- Windows 首版可选启用 D3D12 后端；未启用或非 Windows 平台可编译 CPU 路径与空后端桩。
- 新增/修改解码与视口逻辑要有对应测试或基准：32K×32K 随机视口与 `READ_TILE` 对齐参考解码；4K 视口仅含目标尺寸像素；边缘/越界/旋转正确；硬件/CPU 容差一致；强制硬件失败可回退；内存/显存不超预算。
- 视口性能用 `-DIMAGELOADER_BUILD_BENCH=ON` 产出的 `imageloader_bench` 量（`--size` 可缩小，默认 32K 会写约 3.2 GiB 临时文件）：它流式生成合成 tiled BigTIFF，报首屏/p50/p95、命中率、`source_bytes` 与读盘吞吐，并用 1:1 `NEAREST` 小窗对照生成公式抽查像素。它不是 CTest 用例，变更采样热路径时应先跑基准再提交数据。
- 硬件块性能用 `-DIMAGELOADER_BUILD_HW_BENCH=ON`（且 `IMAGELOADER_WITH_D3D12=ON`）产出的 `imageloader_hw_bench <stream.265> <宽> <高> [次数] [线程]`：同一块分 `fresh`/`warm`/`borrow` 三种形态计时，并带四条 FNV-1a 与 libde265 对照，所以报数字时必须同时报哈希。它只对 ≥4K 有意义（见下一条性能口径），也故意不进 CTest。
- 内存预算来自宿主，不在本仓库写死：`OPEN` 的 `IvpLoadOpenRequest` 与 `IVP_LOAD_SET_BUDGET` 都落到 `Source::SetCpuBudget`（下限 `kMinCacheBytes` 32 MiB），预取队列一律按 `预算/4` 派生。改预算相关逻辑时不要恢复常量限流，也不要让 `INFO` 报的不是真实生效值；`imageloader_bench --budget MiB` 可直接验证端到端封顶。
- 采样热路径（`view_renderer.cpp`）依赖三个不变量，改它之前先跑 `imageloader_bench` 留基线：每层瓦片先摊成 `LevelGrid` 稀疏网格，循环里不要再回到 `unordered_map` 查表；抽头区间要预先夹紧，只有首末行/列算部分覆盖；面积/双线性都用整数 alpha 加权（`1/65535` 在 `acc/acc_a` 里约掉），别把逐抽头除法加回来。`decode_test` 的 "sample reference" 两组用例钉住了这些算术，改动后若失败说明是算术变了而不是性能变了。
- 第三方库启用后补齐 LICENSE/专利说明；HEVC 依赖在 v0.4 前完成许可确认。
- 许可门禁策略尚未拍板；落地前不要照抄 imagegl-plugin 的 licchk 流程。

## 常见陷阱

- **不要越界修改其他仓库**：只改 `imageloader`；不要改 `image-plugin-sdk`、`imagegl-plugin`、`ImageViewer`、`ivplugin-host`、`ivplugin-client`。需要契约变更时先在 `docs/design.md` 写清并标注待评审。
- 不要把 SDK 头文件复制进本仓库；不要把新增功能塞回标准 opcode（`FORMAT_CONVERT` 等）或新增导出符号。
- 不要把路径放进 config，也不要让结构体含指针/变长数组。
- 不要在 `PROBE` 阶段解码像素或初始化 GPU；不要让 `OPEN` 解析整个文件。
- 不要把 HTJ2K 改成"静默整幅解码"：OpenJPH 无 tile/ROI，超预算必须 `OUT_OF_MEMORY` → `NEEDS_PRETILE`，别为了掩掉整层开销就放宽预算。
- 不要把 `READ_VIEW` 实现成「返回源分辨率瓦片交给宿主缩放」，也不要每帧重新整幅解码 JXL/非 grid AVIF。
- 不要把 JPEG XL 的 preview/DC 当成精确随机访问；不要把 HEIF 单帧当成可切 tile。
- 不要无界分配 GPU surface/staging、不要静默吞掉硬件回退；设备丢失要降级并记录诊断。
- 不要提交构建目录、缓存、日志、`out/`、`.vs/` 等生成物。
- 不要在未实测时宣称达到性能目标或硬件覆盖范围。
- 只改文档时同步检查 `README.md` 与 `docs/design.md` 的表述一致，避免矩阵、路线图与分期互相矛盾。

## 提交与协作

- **仅在用户明确要求时提交/推送**；提交前检查 `git status`、`git diff`、`git log --oneline -10`。
- 提交固定使用作者 `starsgreen <starsgreen@sina.com>`，不要改全局 git 配置：
  ```bash
  git -C imageloader -c user.name=starsgreen -c user.email=starsgreen@sina.com commit -m "<message>"
  ```
- 提交信息用 Conventional Commits，英文短句，scope 可用模块名，例如：
  - `docs: expand hardware decoding, viewport, and format schemes`
  - `feat(tiff): index SubIFD pyramid levels for tiled BigTIFF`
  - `fix(viewport): keep hardware fallback per tile`
- 一次提交聚焦一件事；不要夹带无关格式化、生成物或子模块指针变更。
- 新写的方案/说明文档默认留在本地工作区；未经用户明确指令，不要推送到远端（与代码强相关的同步更新除外）。

## 关键文件索引

- 当前能力与 opcode 总览：`README.md`
- 性能基准数字与测量口径：`docs/imageloader-performance.md`（性能数据记在这里，不要在别处另起一份）
- 契约与结构体草案：`docs/design.md` 第 4 节
- 探测/打开与降级：`docs/design.md` 第 6 节
- 解码后端与硬件范围：`docs/design.md` 第 7 节
- 视口采样管线：`docs/design.md` 第 8 节
- 缓存/预算/线程/错误/安全：`docs/design.md` 第 9–12 节
- 格式解码方案：`docs/design.md` 第 13 节
- 性能目标、待定项、分期与目录：`docs/design.md` 第 14–17 节
