// HEIF/AVIF (ISOBMFF) container path (design §13.5): a real AVIF still and a
// grid+alpha AVIF are decoded through dav1d; synthetic HEIF files wrap the
// existing HEVC still in a non-grid and a 2x2 grid access unit (with an alpha
// grid) so the container mapping, edge cell cropping and alpha merge are tested
// without another binary fixture. Malformed variants pin the rejection paths.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "backend_select.h"
#include "bit_reader.h"
#include "decoder_backend.h"
#include "decoder_dav1d.h"
#include "decoder_hevc_cpu.h"
#include "hevc_headers.h"
#include "imageloader/loader_contract.h"
#include "loader_session.h"
#include "source.h"
#include "view_renderer.h"

namespace
{
    using namespace imageloader;

    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckStatus(IvpStatus status, IvpStatus expected, const char* what,
        const std::string& error)
    {
        if (status == expected)
            return;
        std::printf("FAIL %s (status %u, expected %u, error: %s)\n", what,
            static_cast<unsigned>(status), static_cast<unsigned>(expected),
            error.c_str());
        std::fflush(stdout);
        ++g_failures;
    }

    std::vector<uint8_t> ReadData(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return {};
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>());
    }

    std::string TempPath(const char* name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }

    void WriteFile(const std::string& path, const std::vector<uint8_t>& bytes)
    {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    }

    void PutU16BE(std::vector<uint8_t>& out, uint16_t value)
    {
        out.push_back(static_cast<uint8_t>(value >> 8));
        out.push_back(static_cast<uint8_t>(value & 0xffu));
    }

    void PutU32BE(std::vector<uint8_t>& out, uint32_t value)
    {
        out.push_back(static_cast<uint8_t>(value >> 24));
        out.push_back(static_cast<uint8_t>((value >> 16) & 0xffu));
        out.push_back(static_cast<uint8_t>((value >> 8) & 0xffu));
        out.push_back(static_cast<uint8_t>(value & 0xffu));
    }

    std::vector<uint8_t> Box(const char* type, const std::vector<uint8_t>& payload)
    {
        std::vector<uint8_t> out;
        PutU32BE(out, static_cast<uint32_t>(8 + payload.size()));
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }

    std::vector<uint8_t> FullBox(const char* type, uint8_t version,
        uint32_t flags, const std::vector<uint8_t>& payload)
    {
        std::vector<uint8_t> body;
        body.push_back(version);
        body.push_back(static_cast<uint8_t>((flags >> 16) & 0xffu));
        body.push_back(static_cast<uint8_t>((flags >> 8) & 0xffu));
        body.push_back(static_cast<uint8_t>(flags & 0xffu));
        body.insert(body.end(), payload.begin(), payload.end());
        return Box(type, body);
    }

    void AppendBox(std::vector<uint8_t>& out, const std::vector<uint8_t>& box)
    {
        out.insert(out.end(), box.begin(), box.end());
    }

    struct PropertyDef
    {
        std::string type;
        std::vector<uint8_t> payload;
    };

    struct ItemDef
    {
        uint16_t id = 0;
        std::string type;
        std::vector<uint8_t> payload;
        std::vector<uint32_t> properties;
        std::vector<bool> essential;
        uint16_t protection = 0;
        uint16_t method = 0;
        bool override_length = false;
        uint32_t length = 0;
    };

    struct RefDef
    {
        std::string type;
        uint16_t from = 0;
        std::vector<uint16_t> to;
    };

    struct FileSpec
    {
        std::vector<std::string> brands;
        std::vector<PropertyDef> properties;
        std::vector<ItemDef> items;
        std::vector<RefDef> refs;
        uint16_t primary = 1;
        bool iloc_after_iinf = false;
        int iinf_count_delta = 0;
        uint8_t iinf_version = 0;
        bool include_ipro = false;
        bool bad_pitm = false;
    };

    struct ProbeResult
    {
        IvpLoadSourceDesc desc{};
        std::vector<IvpLoadLevelDesc> levels;
    };

    bool ProbeBytes(const std::string& path, const std::vector<uint8_t>& bytes,
        ProbeResult& result, std::string& error, bool quiet = false)
    {
        WriteFile(path, bytes);
        Session session;
        IvpBuffer buffers[2] = {};
        buffers[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[0].desc.role = IVP_ROLE_INPUT;
        buffers[0].desc.size = path.size();
        buffers[0].data = const_cast<char*>(path.data());
        buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[1].desc.role = IVP_ROLE_OUTPUT;
        buffers[1].desc.size = 1024;
        std::vector<uint8_t> out(1024);
        buffers[1].data = out.data();
        IvpInvokeRequest req{};
        req.struct_size = sizeof(req);
        req.opcode = IVP_LOAD_PROBE;
        req.config.kind = IVP_LOAD_CONFIG_PROBE;
        req.buffer_count = 2;
        req.buffers = buffers;
        IvpInvokeResponse resp{};
        resp.struct_size = sizeof(resp);
        resp.buffer_count = 2;
        resp.buffers = buffers;
        const IvpStatus st = session.Dispatch(req, resp);
        if (st != IVP_STATUS_OK || resp.status != IVP_STATUS_OK)
        {
            error = resp.error_text;
            if (!quiet)
                std::printf("probe %s failed: %s\n", path.c_str(), error.c_str());
            return false;
        }
        std::memcpy(&result.desc, out.data(), sizeof(result.desc));
        result.levels.resize(result.desc.level_count);
        if (!result.levels.empty())
        {
            std::memcpy(result.levels.data(),
                out.data() + sizeof(IvpLoadSourceDesc),
                result.levels.size() * sizeof(IvpLoadLevelDesc));
        }
        return true;
    }

    std::vector<uint8_t> BuildIsomff(const FileSpec& spec)
    {
        const std::vector<std::string> brands = spec.brands.empty()
            ? std::vector<std::string>{"avif", "mif1", "miaf"}
            : spec.brands;
        std::vector<uint8_t> ftyp_payload;
        ftyp_payload.insert(ftyp_payload.end(), brands.front().begin(),
            brands.front().end());
        PutU32BE(ftyp_payload, 0);
        for (size_t i = 1; i < brands.size(); ++i)
            ftyp_payload.insert(ftyp_payload.end(), brands[i].begin(),
                brands[i].end());
        const std::vector<uint8_t> ftyp = Box("ftyp", ftyp_payload);

        auto build_meta = [&](const std::vector<uint32_t>& offsets) {
            std::vector<uint8_t> hdlr_payload;
            PutU32BE(hdlr_payload, 0);
            hdlr_payload.insert(hdlr_payload.end(), "pict", "pict" + 4);
            hdlr_payload.insert(hdlr_payload.end(), 12, 0);
            hdlr_payload.insert(hdlr_payload.end(), "ImageLoader", "ImageLoader" + 11);
            hdlr_payload.push_back(0);
            const std::vector<uint8_t> hdlr = FullBox("hdlr", 0, 0, hdlr_payload);

            std::vector<uint8_t> pitm_payload;
            PutU16BE(pitm_payload, spec.bad_pitm ? 0 : spec.primary);
            const std::vector<uint8_t> pitm = FullBox("pitm", 0, 0, pitm_payload);

            std::vector<uint8_t> iinf_payload;
            const uint32_t iinf_count = static_cast<uint32_t>(
                static_cast<int>(spec.items.size()) + spec.iinf_count_delta);
            if (spec.iinf_version == 0)
                PutU16BE(iinf_payload, static_cast<uint16_t>(iinf_count));
            else
                PutU32BE(iinf_payload, iinf_count);
            for (const ItemDef& item : spec.items)
            {
                std::vector<uint8_t> infe_payload;
                PutU16BE(infe_payload, item.id);
                PutU16BE(infe_payload, item.protection);
                infe_payload.insert(infe_payload.end(), item.type.begin(),
                    item.type.end());
                const std::string name = "item" + std::to_string(item.id);
                infe_payload.insert(infe_payload.end(), name.begin(), name.end());
                infe_payload.push_back(0);
                AppendBox(iinf_payload, FullBox("infe", 2, 0, infe_payload));
            }
            const std::vector<uint8_t> iinf =
                FullBox("iinf", spec.iinf_version, 0, iinf_payload);

            bool use_method = false;
            for (const ItemDef& item : spec.items)
                use_method = use_method || item.method != 0 || item.override_length;
            std::vector<uint8_t> iloc_payload;
            iloc_payload.push_back(0x44);
            iloc_payload.push_back(0x00);
            PutU16BE(iloc_payload, static_cast<uint16_t>(spec.items.size()));
            for (size_t i = 0; i < spec.items.size(); ++i)
            {
                const ItemDef& item = spec.items[i];
                PutU16BE(iloc_payload, item.id);
                if (use_method)
                    PutU16BE(iloc_payload, item.method);
                PutU16BE(iloc_payload, 0);
                PutU16BE(iloc_payload, 1);
                PutU32BE(iloc_payload, offsets[i]);
                PutU32BE(iloc_payload, item.override_length
                        ? item.length
                        : static_cast<uint32_t>(item.payload.size()));
            }
            const std::vector<uint8_t> iloc = FullBox("iloc", use_method ? 1 : 0,
                0, iloc_payload);

            std::vector<uint8_t> meta_payload = hdlr;
            AppendBox(meta_payload, pitm);
            if (spec.iloc_after_iinf)
            {
                AppendBox(meta_payload, iinf);
                AppendBox(meta_payload, iloc);
            }
            else
            {
                AppendBox(meta_payload, iloc);
                AppendBox(meta_payload, iinf);
            }

            if (!spec.refs.empty())
            {
                std::vector<uint8_t> iref_payload;
                for (const RefDef& ref : spec.refs)
                {
                    std::vector<uint8_t> body;
                    PutU16BE(body, ref.from);
                    PutU16BE(body, static_cast<uint16_t>(ref.to.size()));
                    for (uint16_t to : ref.to)
                        PutU16BE(body, to);
                    AppendBox(iref_payload, Box(ref.type.c_str(), body));
                }
                AppendBox(meta_payload, FullBox("iref", 0, 0, iref_payload));
            }

            if (!spec.properties.empty())
            {
                std::vector<uint8_t> ipco_payload;
                for (const PropertyDef& property : spec.properties)
                    AppendBox(ipco_payload,
                        Box(property.type.c_str(), property.payload));
                const std::vector<uint8_t> ipco = Box("ipco", ipco_payload);

                std::vector<uint8_t> ipma_payload;
                PutU32BE(ipma_payload, static_cast<uint32_t>(spec.items.size()));
                for (const ItemDef& item : spec.items)
                {
                    PutU16BE(ipma_payload, item.id);
                    ipma_payload.push_back(
                        static_cast<uint8_t>(item.properties.size()));
                    for (size_t j = 0; j < item.properties.size(); ++j)
                    {
                        const bool essential =
                            j < item.essential.size() && item.essential[j];
                        ipma_payload.push_back(static_cast<uint8_t>(
                            (essential ? 0x80u : 0u) |
                            (item.properties[j] & 0x7fu)));
                    }
                }
                const std::vector<uint8_t> ipma =
                    FullBox("ipma", 0, 0, ipma_payload);
                std::vector<uint8_t> iprp_payload;
                AppendBox(iprp_payload, ipco);
                AppendBox(iprp_payload, ipma);
                AppendBox(meta_payload, Box("iprp", iprp_payload));
            }

            if (spec.include_ipro)
                AppendBox(meta_payload, Box("ipro", {}));
            return FullBox("meta", 0, 0, meta_payload);
        };

        std::vector<uint32_t> zero_offsets(spec.items.size(), 0);
        const std::vector<uint8_t> empty_meta = build_meta(zero_offsets);
        const uint64_t mdat_start = ftyp.size() + empty_meta.size() + 8;
        std::vector<uint32_t> offsets(spec.items.size(), 0);
        std::vector<uint8_t> mdat_payload;
        for (size_t i = 0; i < spec.items.size(); ++i)
        {
            offsets[i] = static_cast<uint32_t>(mdat_start + mdat_payload.size());
            mdat_payload.insert(mdat_payload.end(), spec.items[i].payload.begin(),
                spec.items[i].payload.end());
        }
        const std::vector<uint8_t> meta = build_meta(offsets);
        std::vector<uint8_t> out;
        AppendBox(out, ftyp);
        AppendBox(out, meta);
        AppendBox(out, Box("mdat", mdat_payload));
        return out;
    }

    PropertyDef MakeIspe(uint32_t width, uint32_t height)
    {
        std::vector<uint8_t> payload(4, 0);
        PutU32BE(payload, width);
        PutU32BE(payload, height);
        return PropertyDef{"ispe", payload};
    }

    PropertyDef MakeAuxC(const std::string& type)
    {
        std::vector<uint8_t> payload(4, 0);
        payload.insert(payload.end(), type.begin(), type.end());
        payload.push_back(0);
        return PropertyDef{"auxC", payload};
    }

    PropertyDef MakePixi(const std::vector<uint8_t>& bits)
    {
        std::vector<uint8_t> payload(4, 0);
        payload.push_back(static_cast<uint8_t>(bits.size()));
        payload.insert(payload.end(), bits.begin(), bits.end());
        return PropertyDef{"pixi", payload};
    }

    std::vector<uint8_t> MakeGridPayload(uint32_t rows, uint32_t cols,
        uint32_t width, uint32_t height, bool trailing_byte = false)
    {
        std::vector<uint8_t> out;
        out.push_back(0);
        out.push_back(0);
        out.push_back(static_cast<uint8_t>(rows - 1));
        out.push_back(static_cast<uint8_t>(cols - 1));
        PutU16BE(out, static_cast<uint16_t>(width));
        PutU16BE(out, static_cast<uint16_t>(height));
        if (trailing_byte)
            out.push_back(0);
        return out;
    }

    struct HevcFixture
    {
        std::vector<uint8_t> annex_b;
        std::vector<uint8_t> hvcc;
        std::vector<uint8_t> sample;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    HevcFixture LoadHevcFixture()
    {
        HevcFixture fixture;
        fixture.annex_b = ReadData(std::filesystem::path(IMAGELOADER_TEST_DATA_DIR) /
            "hevc_still.265");
        if (fixture.annex_b.empty())
            return fixture;
        std::vector<NalSpan> spans;
        if (!SplitBitstream(fixture.annex_b.data(), fixture.annex_b.size(), spans))
            return fixture;
        std::vector<uint8_t> vps;
        std::vector<uint8_t> sps;
        std::vector<uint8_t> pps;
        std::vector<std::vector<uint8_t>> sample_nals;
        for (const NalSpan& span : spans)
        {
            if (span.size < 2)
                continue;
            const uint32_t type = (span.data[0] >> 1) & 0x3fu;
            std::vector<uint8_t> nal(span.data, span.data + span.size);
            if (type == 32)
                vps = std::move(nal);
            else if (type == 33)
                sps = std::move(nal);
            else if (type == 34)
                pps = std::move(nal);
            else
                sample_nals.push_back(std::move(nal));
        }
        if (vps.empty() || sps.empty() || pps.empty() || sample_nals.empty())
            return fixture;
        HevcSequenceParams params;
        std::string error;
        if (!ParseHevcSpsNal(sps.data(), sps.size(), params, error))
            return fixture;
        fixture.width = params.display_width;
        fixture.height = params.display_height;

        std::vector<uint8_t> hvcc(23, 0);
        hvcc[0] = 1;
        hvcc[1] = static_cast<uint8_t>(params.profile_idc & 0x1fu);
        hvcc[12] = static_cast<uint8_t>(params.level_idc);
        hvcc[13] = 0xf0;
        hvcc[15] = 0xfc;
        hvcc[16] = static_cast<uint8_t>(0xfcu |
            (params.chroma_format_idc & 0x03u));
        hvcc[17] = 0xf8u |
            static_cast<uint8_t>((params.bit_depth_luma - 8) & 0x07u);
        hvcc[18] = 0xf8u |
            static_cast<uint8_t>((params.bit_depth_chroma - 8) & 0x07u);
        hvcc[21] = 0x03;
        hvcc[22] = 3;
        const std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> sets{
            {32, &vps}, {33, &sps}, {34, &pps}};
        for (const auto& entry : sets)
        {
            hvcc.push_back(static_cast<uint8_t>(entry.first));
            PutU16BE(hvcc, 1);
            PutU16BE(hvcc, static_cast<uint16_t>(entry.second->size()));
            hvcc.insert(hvcc.end(), entry.second->begin(),
                entry.second->end());
        }
        fixture.hvcc = std::move(hvcc);
        for (const std::vector<uint8_t>& nal : sample_nals)
        {
            PutU32BE(fixture.sample, static_cast<uint32_t>(nal.size()));
            fixture.sample.insert(fixture.sample.end(), nal.begin(), nal.end());
        }
        return fixture;
    }

    std::vector<uint8_t> BuildHeifDirect(const HevcFixture& fixture,
        bool transform = false, bool protected_item = false,
        uint32_t construction_method = 0, bool iloc_after_iinf = false,
        int iinf_delta = 0, bool bad_extent = false, uint8_t iinf_version = 0)
    {
        FileSpec spec;
        spec.brands = {"mif1", "heic"};
        spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
        spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
        if (transform)
        {
            std::vector<uint8_t> irot_payload(4, 0);
            irot_payload.push_back(0);
            spec.properties.push_back(PropertyDef{"irot", irot_payload});
        }
        spec.properties.push_back(MakePixi({8, 8, 8}));
        ItemDef item;
        item.id = 1;
        item.type = "hvc1";
        item.payload = fixture.sample;
        item.protection = protected_item ? 1 : 0;
        item.method = static_cast<uint16_t>(construction_method);
        const uint16_t pixi_id = transform ? 4 : 3;
        item.properties = {1, 2, pixi_id};
        item.essential = {true, true, false};
        if (transform)
        {
            item.properties.push_back(3);
            item.essential.push_back(true);
        }
        if (bad_extent)
        {
            item.override_length = true;
            item.length = static_cast<uint32_t>(fixture.sample.size() + 100000);
        }
        spec.items.push_back(item);
        spec.iloc_after_iinf = iloc_after_iinf;
        spec.iinf_count_delta = iinf_delta;
        spec.iinf_version = iinf_version;
        return BuildIsomff(spec);
    }

    std::vector<uint8_t> BuildHeifGrid(const HevcFixture& fixture,
        bool with_alpha = true, uint32_t out_w = 200, uint32_t out_h = 100,
        uint32_t rows = 2, uint32_t cols = 2, bool trailing_grid = false,
        bool alpha_bad_ispe = false)
    {
        FileSpec spec;
        spec.brands = {"mif1", "heic"};
        spec.properties.push_back(MakeIspe(out_w, out_h));
        spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
        spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
        spec.properties.push_back(MakeAuxC(
            "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha"));
        spec.properties.push_back(MakePixi({8, 8, 8}));
        if (alpha_bad_ispe)
        {
            spec.properties.push_back(MakeIspe(
                out_w > 1 ? out_w - 1 : out_w + 1, out_h));
        }

        ItemDef color_grid;
        color_grid.id = 1;
        color_grid.type = "grid";
        color_grid.payload = MakeGridPayload(rows, cols, out_w, out_h,
            trailing_grid);
        color_grid.properties = {1};
        color_grid.essential = {true};
        spec.items.push_back(color_grid);
        RefDef color_dimg;
        color_dimg.type = "dimg";
        color_dimg.from = 1;
        uint16_t next_id = 2;
        for (uint32_t i = 0; i < rows * cols; ++i)
            color_dimg.to.push_back(next_id++);
        const std::vector<uint16_t> color_cell_ids = color_dimg.to;
        spec.refs.push_back(color_dimg);

        std::vector<uint16_t> alpha_cell_ids;
        if (with_alpha)
        {
            ItemDef alpha_grid;
            alpha_grid.id = next_id++;
            alpha_grid.type = "grid";
            alpha_grid.payload = MakeGridPayload(rows, cols, out_w, out_h, false);
            alpha_grid.properties = {static_cast<uint32_t>(alpha_bad_ispe ? 6 : 1), 4};
            alpha_grid.essential = {true, true};
            spec.items.push_back(alpha_grid);
            RefDef alpha_dimg;
            alpha_dimg.type = "dimg";
            alpha_dimg.from = alpha_grid.id;
            for (uint32_t i = 0; i < rows * cols; ++i)
                alpha_dimg.to.push_back(next_id++);
            alpha_cell_ids = alpha_dimg.to;
            spec.refs.push_back(alpha_dimg);
            RefDef auxl;
            auxl.type = "auxl";
            auxl.from = alpha_grid.id;
            auxl.to = {1};
            spec.refs.push_back(auxl);
        }

        for (uint16_t id : color_cell_ids)
        {
            ItemDef cell;
            cell.id = id;
            cell.type = "hvc1";
            cell.payload = fixture.sample;
            cell.properties = {2, 3, 5};
            cell.essential = {true, true, false};
            spec.items.push_back(cell);
        }
        for (uint16_t id : alpha_cell_ids)
        {
            ItemDef cell;
            cell.id = id;
            cell.type = "hvc1";
            cell.payload = fixture.sample;
            cell.properties = {2, 3, 5};
            cell.essential = {true, true, false};
            spec.items.push_back(cell);
        }

        spec.primary = 1;
        spec.iloc_after_iinf = true;
        return BuildIsomff(spec);
    }

    // Master is a 2x2 grid twice the size of the HEVC fixture, and item 10 is a
    // thmb thumbnail of the master. The thumbnail can therefore be the very same
    // coded picture as one grid cell: it decodes, and it is genuinely smaller
    // than the master. With smaller == false the thumbnail claims the master's
    // own dimensions, which is what an ignored thmb looks like.
    std::vector<uint8_t> BuildHeifThumbnail(const HevcFixture& fixture,
        bool smaller = true)
    {
        const uint32_t master_w = fixture.width * 2;
        const uint32_t master_h = fixture.height * 2;
        FileSpec spec;
        spec.brands = {"mif1", "heic"};
        spec.properties.push_back(MakeIspe(master_w, master_h));
        spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
        spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
        spec.properties.push_back(MakePixi({8, 8, 8}));

        ItemDef grid;
        grid.id = 1;
        grid.type = "grid";
        grid.payload = MakeGridPayload(2, 2, master_w, master_h);
        grid.properties = {1};
        grid.essential = {true};
        spec.items.push_back(grid);
        RefDef dimg;
        dimg.type = "dimg";
        dimg.from = 1;
        dimg.to = {2, 3, 4, 5};
        spec.refs.push_back(dimg);
        for (uint16_t id = 2; id <= 5; ++id)
        {
            ItemDef cell;
            cell.id = id;
            cell.type = "hvc1";
            cell.payload = fixture.sample;
            cell.properties = {2, 3, 4};
            cell.essential = {true, true, false};
            spec.items.push_back(cell);
        }

        ItemDef thumb;
        thumb.id = 10;
        thumb.type = "hvc1";
        thumb.payload = fixture.sample;
        thumb.properties = smaller ? std::vector<uint32_t>{2, 3, 4}
                                   : std::vector<uint32_t>{1, 3, 4};
        thumb.essential = {true, true, false};
        spec.items.push_back(thumb);
        RefDef thmb;
        thmb.type = "thmb";
        thmb.from = 10;
        thmb.to = {1};
        spec.refs.push_back(thmb);

        spec.primary = 1;
        spec.iloc_after_iinf = true;
        return BuildIsomff(spec);
    }

    IvpStatus OpenBytes(const std::string& path,
        const std::vector<uint8_t>& bytes, std::shared_ptr<Source>& source,
        std::string& error)
    {
        WriteFile(path, bytes);
        return Source::Open(path, 64ull * 1024ull * 1024ull, source, error);
    }

    bool DecodeTile(Source& source, uint32_t tx, uint32_t ty,
        std::shared_ptr<const DecodedTile>& tile, std::string& error,
        uint64_t max_pixels = 0)
    {
        bool hit = false;
        uint64_t bytes_read = 0;
        const IvpStatus status = source.GetTile(0, tx, ty, IVP_FORMAT_RGBA8,
            max_pixels, false, tile, hit, bytes_read, error, nullptr, false);
        return status == IVP_STATUS_OK && tile != nullptr;
    }

    void CheckNear(const uint8_t* pixel, int r, int g, int b, int a,
        const char* what, int tolerance = 24)
    {
        const bool ok = std::abs(static_cast<int>(pixel[0]) - r) <= tolerance &&
            std::abs(static_cast<int>(pixel[1]) - g) <= tolerance &&
            std::abs(static_cast<int>(pixel[2]) - b) <= tolerance &&
            std::abs(static_cast<int>(pixel[3]) - a) <= tolerance;
        if (ok)
            return;
        std::printf("FAIL %s (got %u,%u,%u,%u expected ~%d,%d,%d,%d)\n", what,
            pixel[0], pixel[1], pixel[2], pixel[3], r, g, b, a);
        std::fflush(stdout);
        ++g_failures;
    }

    void TestAvifStill(const std::filesystem::path& data_dir)
    {
        const std::vector<uint8_t> file = ReadData(data_dir / "avif_still.avif");
        if (file.empty())
        {
            Check(false, "avif_still.avif fixture is missing");
            return;
        }
        const std::string path = TempPath("imageloader_isobmff_avif_still.avif");
        ProbeResult probe;
        std::string error;
        Check(ProbeBytes(path, file, probe, error),
            "AVIF still probes successfully");
        if (!error.empty())
            return;
        Check(probe.desc.container == IVP_LOAD_CONTAINER_AVIF,
            "AVIF still reports the AVIF container");
        Check(probe.desc.width == 64 && probe.desc.height == 48,
            "AVIF still geometry");
        Check(probe.desc.level_count == 1, "AVIF still has one level");
        Check(probe.desc.flags ==
                (IVP_LOAD_SOURCE_SINGLE_BLOCK |
                    IVP_LOAD_SOURCE_NO_RANDOM_ACCESS),
            "AVIF non-grid source flags");
        if (!probe.levels.empty())
        {
            const IvpLoadLevelDesc& level = probe.levels[0];
            Check(level.compression == IVP_LOAD_CODEC_AV1,
                "AVIF still codec is AV1");
            Check(level.tile_width == 0 && level.tile_height == 0 &&
                    level.tiles_x == 0 && level.tiles_y == 0,
                "AVIF non-grid level is not tileable");
            Check(level.flags == IVP_LOAD_LEVEL_NO_RANDOM_ACCESS,
                "AVIF non-grid level flags");
            Check(level.format == IVP_FORMAT_RGBA8,
                "AVIF still native level format");
        }

        std::shared_ptr<Source> source;
        error.clear();
        const IvpStatus status = OpenBytes(path, file, source, error);
        if (!Av1SoftwareDecoderAvailable())
        {
            CheckStatus(status, IVP_STATUS_UNSUPPORTED,
                "AVIF without dav1d is unsupported", error);
            Check(error.find("AV1") != std::string::npos,
                "AVIF without dav1d names the missing decoder");
            return;
        }
        CheckStatus(status, IVP_STATUS_OK, "AVIF still opens", error);
        if (status != IVP_STATUS_OK || !source)
            return;
        Check(source->Container() == IVP_LOAD_CONTAINER_AVIF,
            "AVIF source container");
        Check(std::string(source->FormatName()) == "AVIF",
            "AVIF source format name");

        std::shared_ptr<const DecodedTile> tile;
        error.clear();
        Check(DecodeTile(*source, 0, 0, tile, error), "AVIF still tile decodes");
        if (!tile)
            return;
        Check(tile->width == 64 && tile->height == 48,
            "AVIF still tile geometry");
        Check(tile->stride == 64 * 4, "AVIF still tile stride");
        Check(tile->pixels.size() == 64u * 48u * 4u,
            "AVIF still tile pixels");
        Check(source->LastBackend() == IVP_LOAD_BACKEND_CPU,
            "AVIF still is served by the CPU backend");
        Check(source->Stats().hardware_fallbacks == 0,
            "AVIF software decode does not count a hardware fallback");
        const auto pixel = [&](uint32_t x, uint32_t y) {
            return &tile->pixels[(static_cast<size_t>(y) * 64 + x) * 4];
        };
        CheckNear(pixel(16, 12), 240, 20, 20, 255, "AVIF still top-left red");
        CheckNear(pixel(48, 12), 20, 220, 20, 255, "AVIF still top-right green");
        CheckNear(pixel(16, 36), 20, 20, 230, 255, "AVIF still bottom-left blue");
        CheckNear(pixel(48, 36), 230, 230, 20, 255, "AVIF still bottom-right yellow");
    }

    void TestAvifGridAlpha(const std::filesystem::path& data_dir)
    {
        const std::vector<uint8_t> file = ReadData(data_dir / "avif_grid_alpha.avif");
        if (file.empty())
        {
            Check(false, "avif_grid_alpha.avif fixture is missing");
            return;
        }
        const std::string path = TempPath("imageloader_isobmff_avif_grid.avif");
        ProbeResult probe;
        std::string error;
        Check(ProbeBytes(path, file, probe, error),
            "AVIF grid+alpha probes successfully");
        if (!error.empty())
            return;
        Check(probe.desc.container == IVP_LOAD_CONTAINER_AVIF,
            "AVIF grid container");
        Check(probe.desc.flags == IVP_LOAD_SOURCE_GRID,
            "AVIF grid source flags");
        Check(probe.desc.width == 64 && probe.desc.height == 48,
            "AVIF grid output geometry");
        if (!probe.levels.empty())
        {
            const IvpLoadLevelDesc& level = probe.levels[0];
            Check(level.compression == IVP_LOAD_CODEC_AV1,
                "AVIF grid codec is AV1");
            Check(level.tile_width == 32 && level.tile_height == 24 &&
                    level.tiles_x == 2 && level.tiles_y == 2,
                "AVIF grid tile mapping");
            Check(level.flags == IVP_LOAD_LEVEL_GRID,
                "AVIF grid level flags");
        }

        std::shared_ptr<Source> source;
        error.clear();
        const IvpStatus status = OpenBytes(path, file, source, error);
        if (!Av1SoftwareDecoderAvailable())
        {
            CheckStatus(status, IVP_STATUS_UNSUPPORTED,
                "AVIF grid without dav1d is unsupported", error);
            return;
        }
        CheckStatus(status, IVP_STATUS_OK, "AVIF grid+alpha opens", error);
        if (status != IVP_STATUS_OK || !source)
            return;

        struct CellExpect
        {
            uint32_t tx;
            uint32_t ty;
            int r;
            int g;
            int b;
            int a;
        };
        const CellExpect cells[] = {
            {0, 0, 240, 20, 20, 240},
            {1, 0, 20, 220, 20, 160},
            {0, 1, 20, 20, 230, 80},
            {1, 1, 230, 230, 20, 16},
        };
        for (const CellExpect& expected : cells)
        {
            std::shared_ptr<const DecodedTile> tile;
            error.clear();
            Check(DecodeTile(*source, expected.tx, expected.ty, tile, error),
                "AVIF grid cell decodes");
            if (!tile)
                continue;
            Check(tile->width == 32 && tile->height == 24,
                "AVIF grid cell geometry");
            const uint8_t* pixel = &tile->pixels[
                (12u * tile->stride) + 16u * 4u];
            CheckNear(pixel, expected.r, expected.g, expected.b, expected.a,
                "AVIF grid cell color and alpha", 32);
        }
    }

    void TestHeifDirect(const HevcFixture& fixture, const std::string& path)
    {
        const std::vector<uint8_t> file = BuildHeifDirect(fixture);
        ProbeResult probe;
        std::string error;
        Check(ProbeBytes(path, file, probe, error),
            "HEIF direct probes successfully");
        if (!error.empty())
            return;
        Check(probe.desc.container == IVP_LOAD_CONTAINER_HEIF,
            "HEIF direct container");
        Check(probe.desc.width == fixture.width &&
                probe.desc.height == fixture.height,
            "HEIF direct geometry");
        Check(probe.desc.flags ==
                (IVP_LOAD_SOURCE_SINGLE_BLOCK |
                    IVP_LOAD_SOURCE_NO_RANDOM_ACCESS),
            "HEIF direct source flags");
        if (!probe.levels.empty())
        {
            const IvpLoadLevelDesc& level = probe.levels[0];
            Check(level.compression == IVP_LOAD_CODEC_HEVC,
                "HEIF direct codec is HEVC");
            Check(level.flags == IVP_LOAD_LEVEL_NO_RANDOM_ACCESS,
                "HEIF direct level flags");
            Check(level.tile_width == 0 && level.tiles_x == 0,
                "HEIF direct level is not tileable");
        }
        if (!HevcSoftwareDecoderAvailable())
            return;

        std::shared_ptr<Source> source;
        error.clear();
        CheckStatus(OpenBytes(path, file, source, error), IVP_STATUS_OK,
            "HEIF direct opens", error);
        if (!source)
            return;

        std::shared_ptr<const DecodedTile> tile;
        error.clear();
        Check(DecodeTile(*source, 0, 0, tile, error), "HEIF direct tile decodes");
        if (!tile)
            return;
        Check(tile->width == fixture.width && tile->height == fixture.height,
            "HEIF direct tile geometry");

        BackendSet reference;
        DecodeBlockRequest request;
        request.codec = IVP_LOAD_CODEC_HEVC;
        request.data = fixture.annex_b.data();
        request.size = fixture.annex_b.size();
        request.width = fixture.width;
        request.height = fixture.height;
        request.target_format = IVP_FORMAT_RGBA8;
        DecodedTile expected;
        std::string reference_error;
        CheckStatus(reference.DecodePixels(request, expected, reference_error),
            IVP_STATUS_OK, "reference HEVC still decodes", reference_error);
        Check(tile->pixels == expected.pixels,
            "HEIF direct pixels match the reference HEVC decode");
    }

    void TestHeifGridAlpha(const HevcFixture& fixture, const std::string& path)
    {
        const uint32_t out_w = 200;
        const uint32_t out_h = 100;
        const std::vector<uint8_t> file = BuildHeifGrid(fixture, true, out_w,
            out_h, 2, 2, false);
        ProbeResult probe;
        std::string error;
        Check(ProbeBytes(path, file, probe, error),
            "HEIF grid+alpha probes successfully");
        if (!error.empty())
            return;
        Check(probe.desc.container == IVP_LOAD_CONTAINER_HEIF,
            "HEIF grid container");
        Check(probe.desc.flags == IVP_LOAD_SOURCE_GRID,
            "HEIF grid source flags");
        Check(probe.desc.width == out_w && probe.desc.height == out_h,
            "HEIF grid output geometry");
        if (!probe.levels.empty())
        {
            const IvpLoadLevelDesc& level = probe.levels[0];
            Check(level.width == out_w && level.height == out_h,
                "HEIF grid level geometry");
            Check(level.tile_width == fixture.width &&
                    level.tile_height == fixture.height &&
                    level.tiles_x == 2 && level.tiles_y == 2,
                "HEIF grid tile mapping");
            Check(level.flags == IVP_LOAD_LEVEL_GRID,
                "HEIF grid level flags");
        }
        if (!HevcSoftwareDecoderAvailable())
            return;

        std::shared_ptr<Source> source;
        error.clear();
        CheckStatus(OpenBytes(path, file, source, error), IVP_STATUS_OK,
            "HEIF grid+alpha opens", error);
        if (!source)
            return;

        struct TileExpect
        {
            uint32_t tx;
            uint32_t ty;
            uint32_t w;
            uint32_t h;
        };
        const TileExpect tiles[] = {
            {0, 0, fixture.width, fixture.height},
            {1, 0, out_w - fixture.width, fixture.height},
            {0, 1, fixture.width, out_h - fixture.height},
            {1, 1, out_w - fixture.width, out_h - fixture.height},
        };
        std::shared_ptr<const DecodedTile> full;
        error.clear();
        Check(DecodeTile(*source, 0, 0, full, error), "HEIF grid cell (0,0) decodes");
        if (!full)
            return;
        for (const TileExpect& expected : tiles)
        {
            std::shared_ptr<const DecodedTile> tile;
            error.clear();
            Check(DecodeTile(*source, expected.tx, expected.ty, tile, error),
                "HEIF grid edge cell decodes");
            if (!tile)
                continue;
            Check(tile->width == expected.w && tile->height == expected.h,
                "HEIF grid edge cell is cropped to the output");
            if (tile->width != expected.w || tile->height != expected.h)
                continue;
            bool crop_ok = true;
            bool alpha_ok = true;
            for (uint32_t y = 0; y < tile->height; ++y)
            {
                for (uint32_t x = 0; x < tile->width; ++x)
                {
                    const uint8_t* pixel = &tile->pixels[
                        static_cast<size_t>(y) * tile->stride + x * 4];
                    const uint8_t* source_pixel = &full->pixels[
                        static_cast<size_t>(y) * full->stride + x * 4];
                    if (std::memcmp(pixel, source_pixel, 3) != 0)
                        crop_ok = false;
                    if (pixel[3] != pixel[0])
                        alpha_ok = false;
                }
            }
            Check(crop_ok, "HEIF grid edge cell pixels match the tile origin");
            Check(alpha_ok, "HEIF grid alpha channel comes from the alpha item");
        }
    }

    void TestHeifThumbnail(const HevcFixture& fixture, const std::string& path)
    {
        const std::vector<uint8_t> file = BuildHeifThumbnail(fixture);
        ProbeResult probe;
        std::string error;
        Check(ProbeBytes(path, file, probe, error),
            "HEIF thumbnail probes successfully");
        if (!error.empty())
            return;
        Check(probe.desc.width == fixture.width * 2 &&
                probe.desc.height == fixture.height * 2,
            "HEIF thumbnail master geometry");
        Check(probe.desc.level_count == 2,
            "thmb reference adds a second level");
        Check(probe.desc.flags == (IVP_LOAD_SOURCE_GRID |
                                    IVP_LOAD_SOURCE_NATIVE_PYRAMID |
                                    IVP_LOAD_SOURCE_PREVIEW_AVAILABLE),
            "thmb marks the source as pyramid plus preview");
        if (probe.levels.size() == 2)
        {
            const IvpLoadLevelDesc& preview = probe.levels[1];
            Check(preview.width == fixture.width &&
                    preview.height == fixture.height,
                "thumbnail level geometry comes from the thmb item");
            Check(preview.compression == IVP_LOAD_CODEC_HEVC,
                "thumbnail level codec");
            Check(preview.flags == (IVP_LOAD_LEVEL_NO_RANDOM_ACCESS |
                                      IVP_LOAD_LEVEL_PREVIEW_AVAILABLE),
                "thumbnail level flags");
            Check(preview.tile_width == 0 && preview.tiles_x == 0 &&
                    preview.tile_height == 0 && preview.tiles_y == 0,
                "thumbnail level is not tileable");
        }

        // A thumbnail that is not smaller than its master cannot stand in for a
        // coarse level and must be ignored rather than reported as a level.
        const std::vector<uint8_t> oversized =
            BuildHeifThumbnail(fixture, false);
        ProbeResult flat;
        error.clear();
        Check(ProbeBytes(path, oversized, flat, error),
            "HEIF thumbnail-sized item still probes");
        Check(flat.desc.level_count == 1,
            "a thumbnail that is not a reduction is ignored");

        std::shared_ptr<Source> source;
        error.clear();
        CheckStatus(OpenBytes(path, file, source, error), IVP_STATUS_OK,
            "HEIF thumbnail opens", error);
        if (source == nullptr)
            return;
        Check(source->LevelCount() == 2, "opened source exposes two levels");

        // A quarter-size view is below the thumbnail's own half scale, so the
        // thumbnail is the coarsest level that still covers the request. NEAREST
        // keeps the adjacent-level blend out of the way, since that blend would
        // pull the whole grid back in.
        IvpLoadViewRequest request{};
        request.struct_size = sizeof(request);
        request.src_width = static_cast<double>(probe.desc.width);
        request.src_height = static_cast<double>(probe.desc.height);
        request.dst_width = static_cast<uint32_t>(probe.desc.width / 4);
        request.dst_height = static_cast<uint32_t>(probe.desc.height / 4);
        request.format = IVP_FORMAT_RGB8;
        request.filter = IVP_LOAD_FILTER_NEAREST;
        ViewPlan plan;
        error.clear();
        CheckStatus(PlanView(*source, request, plan, error), IVP_STATUS_OK,
            "thumbnail viewport plans", error);
        Check(plan.level == 1, "quarter-size viewport picks the thumbnail level");
        Check(plan.blend_weight == 0.0 && plan.blend_level == plan.level,
            "thumbnail viewport does not blend");

        std::vector<uint8_t> pixels(static_cast<size_t>(plan.out_width) *
            plan.out_height * 3);
        IvpLoadViewInfo info{};
        const std::function<bool()> none;
        error.clear();
        CheckStatus(RenderView(*source, plan, nullptr, pixels.data(),
                        static_cast<size_t>(plan.out_width) * 3, info, none,
                        none, error),
            IVP_STATUS_OK, "thumbnail viewport renders", error);
        Check((info.flags & IVP_LOAD_INFO_LOD_BLEND) == 0,
            "rendered thumbnail viewport reports no LOD blend");
        bool painted = false;
        for (uint8_t value : pixels)
        {
            if (value != 0)
            {
                painted = true;
                break;
            }
        }
        Check(painted, "thumbnail viewport has pixels");

        // The full-resolution grid level must keep working next to the thumbnail.
        std::shared_ptr<const DecodedTile> tile;
        error.clear();
        Check(DecodeTile(*source, 0, 0, tile, error),
            "grid cell still decodes with a thumbnail present");
        if (tile)
        {
            Check(tile->width == fixture.width &&
                    tile->height == fixture.height,
                "grid cell geometry with a thumbnail present");
        }
    }

    void TestMalformed(const HevcFixture& fixture, const std::string& path)
    {
        auto expect_open = [&](const std::vector<uint8_t>& file,
                               IvpStatus expected, const char* what,
                               const char* error_fragment) {
            std::shared_ptr<Source> source;
            std::string error;
            const IvpStatus status = OpenBytes(path, file, source, error);
            CheckStatus(status, expected, what, error);
            if (error_fragment != nullptr &&
                error.find(error_fragment) == std::string::npos)
            {
                std::printf("FAIL %s error text lacks '%s': %s\n", what,
                    error_fragment, error.c_str());
                std::fflush(stdout);
                ++g_failures;
            }
        };

        {
            FileSpec spec;
            spec.brands = {"avis", "avif"};
            spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
            spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
            spec.properties.push_back(MakePixi({8, 8, 8}));
            ItemDef item;
            item.id = 1;
            item.type = "hvc1";
            item.payload = fixture.sample;
            item.properties = {1, 2, 3};
            item.essential = {true, true, false};
            spec.items.push_back(item);
            expect_open(BuildIsomff(spec), IVP_STATUS_UNSUPPORTED,
                "AVIF/HEIF sequence brand is unsupported", "sequence");
        }
        expect_open(BuildHeifDirect(fixture, true), IVP_STATUS_UNSUPPORTED,
            "clap/irot/imir is unsupported", "not supported");
        expect_open(BuildHeifDirect(fixture, false, true),
            IVP_STATUS_UNSUPPORTED, "protected item is unsupported",
            "protected");
        expect_open(BuildHeifDirect(fixture, false, false, 2),
            IVP_STATUS_UNSUPPORTED, "iloc construction_method=2 is unsupported",
            "construction_method");
        expect_open(BuildHeifDirect(fixture, false, false, 0, true),
            IVP_STATUS_OK, "iloc before/after iinf both work", nullptr);
        expect_open(BuildHeifDirect(fixture, false, false, 0, false, -1),
            IVP_STATUS_PLUGIN_ERROR, "iinf count mismatch is rejected",
            "disagrees");
        expect_open(BuildHeifDirect(fixture, false, false, 0, false, 0, true),
            IVP_STATUS_PLUGIN_ERROR, "extent past the file is rejected",
            "outside the file");
        expect_open(BuildHeifDirect(fixture, false, false, 0, false, 0, false, 2),
            IVP_STATUS_UNSUPPORTED, "unsupported iinf version is rejected",
            "iinf version");

        {
            FileSpec spec;
            spec.brands = {"mif1", "heic"};
            spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
            spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
            spec.properties.push_back(MakeAuxC(
                "urn:mpeg:mpegB:cicp:systems:auxiliary:depth"));
            spec.properties.push_back(MakePixi({8, 8, 8}));
            ItemDef primary;
            primary.id = 1;
            primary.type = "hvc1";
            primary.payload = fixture.sample;
            primary.properties = {1, 2, 4};
            primary.essential = {true, true, false};
            ItemDef aux;
            aux.id = 2;
            aux.type = "hvc1";
            aux.payload = fixture.sample;
            aux.properties = {1, 2, 3, 4};
            aux.essential = {true, true, true, false};
            spec.items = {primary, aux};
            spec.refs.push_back(RefDef{"auxl", 2, {1}});
            spec.primary = 1;
            expect_open(BuildIsomff(spec), IVP_STATUS_UNSUPPORTED,
                "non-alpha auxiliary item is unsupported", "not an alpha");
        }
        {
            FileSpec spec;
            spec.brands = {"mif1", "heic"};
            spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
            spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
            spec.properties.push_back(MakeAuxC(
                "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha"));
            spec.properties.push_back(MakePixi({8, 8, 8}));
            ItemDef primary;
            primary.id = 1;
            primary.type = "hvc1";
            primary.payload = fixture.sample;
            primary.properties = {1, 2, 4};
            primary.essential = {true, true, false};
            spec.items = {primary};
            spec.refs.push_back(RefDef{"auxl", 3, {1}});
            spec.primary = 1;
            expect_open(BuildIsomff(spec), IVP_STATUS_PLUGIN_ERROR,
                "missing auxiliary item is rejected", "missing");
        }
        {
            FileSpec spec;
            spec.brands = {"mif1", "heic"};
            spec.properties.push_back(MakeIspe(fixture.width, fixture.height));
            spec.properties.push_back(PropertyDef{"hvcC", fixture.hvcc});
            spec.properties.push_back(MakeAuxC(
                "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha"));
            spec.properties.push_back(MakePixi({8, 8, 8}));
            ItemDef primary;
            primary.id = 1;
            primary.type = "hvc1";
            primary.payload = fixture.sample;
            primary.properties = {1, 2, 4};
            primary.essential = {true, true, false};
            ItemDef alpha1;
            alpha1.id = 2;
            alpha1.type = "hvc1";
            alpha1.payload = fixture.sample;
            alpha1.properties = {1, 2, 3, 4};
            alpha1.essential = {true, true, true, false};
            ItemDef alpha2;
            alpha2.id = 3;
            alpha2.type = "hvc1";
            alpha2.payload = fixture.sample;
            alpha2.properties = {1, 2, 3, 4};
            alpha2.essential = {true, true, true, false};
            spec.items = {primary, alpha1, alpha2};
            spec.refs.push_back(RefDef{"auxl", 2, {1}});
            spec.refs.push_back(RefDef{"auxl", 3, {1}});
            spec.primary = 1;
            expect_open(BuildIsomff(spec), IVP_STATUS_PLUGIN_ERROR,
                "multiple alpha items are rejected", "multiple alpha");
        }
        expect_open(BuildHeifGrid(fixture, true, 200, 100, 2, 2, true),
            IVP_STATUS_PLUGIN_ERROR, "grid payload trailing bytes are rejected",
            "trailing");
        expect_open(BuildHeifGrid(fixture, true, 200, 100, 2, 2, false, true),
            IVP_STATUS_PLUGIN_ERROR, "alpha grid ispe mismatch is rejected",
            "alpha grid ispe");
        expect_open(BuildHeifGrid(fixture, false, 300, 100, 2, 2, false),
            IVP_STATUS_PLUGIN_ERROR, "grid dimensions past its cells are rejected",
            "do not fit");

        if (HevcSoftwareDecoderAvailable())
        {
            std::shared_ptr<Source> source;
            std::string error;
            CheckStatus(OpenBytes(path, BuildHeifDirect(fixture), source, error),
                IVP_STATUS_OK, "direct HEIF opens for budget test", error);
            if (source)
            {
                std::shared_ptr<const DecodedTile> tile;
                error.clear();
                bool hit = false;
                uint64_t bytes_read = 0;
                std::shared_ptr<const DecodedTile> out;
                const IvpStatus status = source->GetTile(0, 0, 0,
                    IVP_FORMAT_RGBA8, 100, false, out, hit, bytes_read, error,
                    nullptr, false);
                (void)tile;
                CheckStatus(status, IVP_STATUS_OUT_OF_MEMORY,
                    "decode pixel budget is enforced", error);
            }
        }
    }
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::filesystem::path data_dir(IMAGELOADER_TEST_DATA_DIR);
    const std::string temp_dir = TempPath("imageloader_isobmff_temp");

    HevcFixture fixture = LoadHevcFixture();
    Check(!fixture.annex_b.empty(), "HEVC fixture is missing");
    Check(!fixture.hvcc.empty() && !fixture.sample.empty(),
        "HEVC fixture did not split into parameter sets and sample");

    TestAvifStill(data_dir);
    TestAvifGridAlpha(data_dir);
    if (!fixture.hvcc.empty() && !fixture.sample.empty() &&
        HevcSoftwareDecoderAvailable())
    {
        const std::string direct_path =
            TempPath("imageloader_isobmff_heif_direct.heic");
        const std::string grid_path =
            TempPath("imageloader_isobmff_heif_grid.heic");
        const std::string thumb_path =
            TempPath("imageloader_isobmff_heif_thumb.heic");
        const std::string bad_path =
            TempPath("imageloader_isobmff_heif_bad.heic");
        TestHeifDirect(fixture, direct_path);
        TestHeifGridAlpha(fixture, grid_path);
        TestHeifThumbnail(fixture, thumb_path);
        TestMalformed(fixture, bad_path);
        std::error_code ec;
        std::filesystem::remove(direct_path, ec);
        std::filesystem::remove(grid_path, ec);
        std::filesystem::remove(thumb_path, ec);
        std::filesystem::remove(bad_path, ec);
    }
    std::error_code ec;
    std::filesystem::remove(temp_dir, ec);

    if (g_failures != 0)
    {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("isobmff tests passed\n");
    return 0;
}
