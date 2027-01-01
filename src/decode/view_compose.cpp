#include "view_compose.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "imageloader/loader_contract.h"

#ifdef IMAGELOADER_HAS_D3D12
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif

namespace imageloader
{
    namespace view_compose
    {
        namespace
        {
            uint32_t EnvUint(const char* name, uint32_t fallback)
            {
                const char* text = std::getenv(name);
                if (text == nullptr || *text == '\0')
                    return fallback;
                char* end = nullptr;
                const unsigned long value = std::strtoul(text, &end, 10);
                if (end == text)
                    return fallback;
                return static_cast<uint32_t>(value);
            }

            bool EnvFlag(const char* name, bool fallback)
            {
                const char* text = std::getenv(name);
                if (text == nullptr || *text == '\0')
                    return fallback;
                return !(text[0] == '0' && text[1] == '\0');
            }

            // The atlas budget. A view that needs more than this is a huge
            // downscaled overview whose tiles are the expensive part anyway; the
            // CPU kernel serves it and no device memory is reserved for it.
            //
            // Read every call, not cached in a static: the switch is what a test
            // flips to render the same frame both ways, and a cached answer would
            // make the two runs disagree about which path they took.
            uint64_t MaxAtlasBytes()
            {
                return static_cast<uint64_t>(
                    EnvUint("IMAGELOADER_D3D12_GPU_VIEW_MAX_MB", 256)) *
                    1024ull * 1024ull;
            }

            bool StatsEnabled()
            {
                static const bool on = EnvFlag("IMAGELOADER_D3D12_TRACE", false);
                return on;
            }

#ifdef IMAGELOADER_HAS_D3D12
            using Microsoft::WRL::ComPtr;

            // The shader the CPU kernel's two landed branches transcribe. The
            // sample position uses the same (px + 0.5) / out * length mapping;
            // `(int)sx` truncates toward zero, which is floor for the
            // non-negative values the bounds check lets through -- the same floor
            // the CPU kernel takes, so a sample that lands exactly on an integer
            // boundary lands on the same texel on both sides. (The probe showed
            // what happens when the shader nudges the coordinate with an epsilon
            // instead: at an exact 2x downscale the two sides disagree by one
            // column. Don't add one.)
            //
            // NEAREST (`filter == 1`) is a texel copy on both sides. BILINEAR
            // (`filter == 2`) reproduces SampleGrid's four-tap kernel: the same
            // clamp-to-level-edge taps, the same weights from `sx - 0.5`, and --
            // the part a hardware sampler cannot do -- the alpha-weighted
            // normalisation `sum(rgb * w * a) / sum(w * a)`. Radii do not enter:
            // this is the enlarge kernel, the AREA box filter for shrinking is
            // still CPU-only.
            const char* kComposeShader = R"(
RWTexture2D<float4> dst : register(u0);
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);

cbuffer Params : register(b0)
{
    uint out_w;
    uint out_h;
    uint atr_w;
    uint atr_h;
    uint level_w;
    uint level_h;
    uint rotation;
    uint flip;
    float lx0;
    float ly0;
    float lw;
    float lh;
    uint region_x;
    uint region_y;
    uint filter;
    float fw_x;
    float fw_y;
};

// The CPU kernel quantises to 16 bits and the RGBA8 writer then drops the low
// byte (`pixel.r >> 8`), so the shader has to run the same two steps. A plain
// round(v * 255) puts its threshold a hair elsewhere and would disagree on
// interpolated pixels that sit right on a boundary.
float Quantize8(float value)
{
    float v16 = min(65535.0, floor(value * 65535.0 + 0.5));
    return (float)((uint)v16 >> 8) * (1.0 / 255.0);
}

// A tap outside the atlas is a tile this frame does not hold: the CPU kernel
// weights it by its alpha, so returning zero is what it does too. The region is
// a tile-aligned rect with a 2-pixel margin, so a bilinear tap one pixel outside
// the view rect is still inside it -- this is a guard, not a common path.
float4 Tap(int gx, int gy)
{
    int ix = gx - (int)region_x;
    int iy = gy - (int)region_y;
    if (ix < 0 || iy < 0 || ix >= (int)atr_w || iy >= (int)atr_h)
        return float4(0.0, 0.0, 0.0, 0.0);
    return src.Load(int3(ix, iy, 0));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= out_w || id.y >= out_h)
        return;
    float u = ((float)id.x + 0.5) / (float)out_w;
    float v = ((float)id.y + 0.5) / (float)out_h;
    float u0 = u;
    float v0 = v;
    if (rotation == 90)
    {
        u0 = v;
        v0 = 1.0 - u;
    }
    else if (rotation == 180)
    {
        u0 = 1.0 - u;
        v0 = 1.0 - v;
    }
    else if (rotation == 270)
    {
        u0 = 1.0 - v;
        v0 = u;
    }
    if ((flip & 1) != 0)
        u0 = 1.0 - u0;
    if ((flip & 2) != 0)
        v0 = 1.0 - v0;
    float sx = lx0 + u0 * lw;
    float sy = ly0 + v0 * lh;
    // Outside the level is transparent black on the CPU side (SampleGrid's
    // bounds test), and outside the atlas is a view whose tile did not make it
    // into the region; both write zero rather than clamping to an edge pixel.
    if (!(sx >= 0.0) || !(sy >= 0.0) ||
        !(sx < (float)level_w) || !(sy < (float)level_h))
    {
        dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    if (filter == 2)
    {
        float fx = sx - 0.5;
        float fy = sy - 0.5;
        int x0 = (int)floor(fx);
        int y0 = (int)floor(fy);
        float ax = fx - (float)x0;
        float ay = fy - (float)y0;
        int x_max = (int)level_w - 1;
        int y_max = (int)level_h - 1;
        int cx0 = clamp(x0, 0, x_max);
        int cx1 = clamp(x0 + 1, 0, x_max);
        int cy0 = clamp(y0, 0, y_max);
        int cy1 = clamp(y0 + 1, 0, y_max);
        // A sample that lands on a texel centre (the 100 % pan, where AUTO picks
        // BILINEAR with a footprint of exactly 1) is a copy on the CPU as well:
        // three taps weigh nothing and the division is exact. Copying here makes
        // that case bit-exact instead of merely inside a rounding step.
        if (ax == 0.0 && ay == 0.0)
        {
            int ix = cx0 - (int)region_x;
            int iy = cy0 - (int)region_y;
            if (ix < 0 || iy < 0 || ix >= (int)atr_w || iy >= (int)atr_h)
            {
                dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
                return;
            }
            dst[id.xy] = src.Load(int3(ix, iy, 0));
            return;
        }
        float4 p00 = Tap(cx0, cy0);
        float4 p10 = Tap(cx1, cy0);
        float4 p01 = Tap(cx0, cy1);
        float4 p11 = Tap(cx1, cy1);
        float4 wgt = float4((1.0 - ax) * (1.0 - ay), ax * (1.0 - ay),
            (1.0 - ax) * ay, ax * ay);
        float4 sw = wgt * float4(p00.a, p10.a, p01.a, p11.a);
        float3 sum_rgb = p00.rgb * sw.x + p10.rgb * sw.y +
            p01.rgb * sw.z + p11.rgb * sw.w;
        float sum_a = sw.x + sw.y + sw.z + sw.w;
        if (sum_a <= 0.0)
        {
            dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        float3 colour = sum_rgb / sum_a;
        dst[id.xy] = float4(Quantize8(colour.r), Quantize8(colour.g),
            Quantize8(colour.b), Quantize8(sum_a));
        return;
    }
    if (filter == 4)
    {
        // AREA, the shrinking kernel: an axis-aligned box of the footprint
        // around the sample, weighted by coverage. Only the first and last row
        // and column of the box carry a partial weight, exactly like
        // SampleArea's cursor loop, and a tap outside the level or the atlas
        // weighs nothing -- the CPU grid drops those the same way, so the rects
        // agree even where the view straddles a level edge.
        float x0 = sx - fw_x * 0.5;
        float x1 = sx + fw_x * 0.5;
        float y0 = sy - fw_y * 0.5;
        float y1 = sy + fw_y * 0.5;
        float total = (x1 - x0) * (y1 - y0);
        if (!(total > 0.0))
        {
            dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        int ix_lo = max(0, (int)floor(x0));
        int ix_hi = min((int)level_w, (int)ceil(x1));
        int iy_lo = max(0, (int)floor(y0));
        int iy_hi = min((int)level_h, (int)ceil(y1));
        if (ix_lo >= ix_hi || iy_lo >= iy_hi)
        {
            dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        float3 acc_rgb = float3(0.0, 0.0, 0.0);
        float acc_a = 0.0;
        [loop] for (int iy = iy_lo; iy < iy_hi; ++iy)
        {
            float wy = (iy == iy_lo || iy == iy_hi - 1)
                ? min(y1, (float)(iy + 1)) - max(y0, (float)iy)
                : 1.0;
            if (wy <= 0.0)
                continue;
            [loop] for (int ix = ix_lo; ix < ix_hi; ++ix)
            {
                float wx = (ix == ix_lo || ix == ix_hi - 1)
                    ? min(x1, (float)(ix + 1)) - max(x0, (float)ix)
                    : 1.0;
                if (wx <= 0.0)
                    continue;
                float4 p = Tap(ix, iy);
                float wgt = wx * wy * p.a;
                acc_rgb += p.rgb * wgt;
                acc_a += wgt;
            }
        }
        if (acc_a <= 0.0)
        {
            dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        float3 boxed = acc_rgb / acc_a;
        // The alpha of an area sample is the covered fraction of the whole
        // footprint, so a box that runs past the level edge fades out instead
        // of claiming full coverage.
        dst[id.xy] = float4(Quantize8(boxed.r), Quantize8(boxed.g),
            Quantize8(boxed.b), Quantize8(acc_a / total));
        return;
    }
    int ix = (int)sx - (int)region_x;
    int iy = (int)sy - (int)region_y;
    if (ix < 0 || iy < 0 || ix >= (int)atr_w || iy >= (int)atr_h)
    {
        dst[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    dst[id.xy] = src.Load(int3(ix, iy, 0));
}
)";

            std::string Hex(HRESULT hr)
            {
                char text[16];
                std::snprintf(text, sizeof(text), "0x%08lx",
                    static_cast<unsigned long>(hr));
                return text;
            }

            uint64_t Micros(std::chrono::steady_clock::time_point from,
                std::chrono::steady_clock::time_point to)
            {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(to -
                        from).count());
            }

            // Everything one frame needs, kept across frames: the device and its
            // pipeline are expensive to build (a PSO plus a D3DCompile), and the
            // four resources only grow, so a pan at 1:1 reuses all of it and pays
            // nothing but the two transfers.
            struct ComposeDevice
            {
                ComPtr<ID3D12Device> device;
                ComPtr<ID3D12CommandQueue> queue;
                ComPtr<ID3D12CommandAllocator> allocator;
                ComPtr<ID3D12GraphicsCommandList> list;
                ComPtr<ID3D12Fence> fence;
                HANDLE event = nullptr;
                uint64_t fence_value = 0;
                ComPtr<ID3D12RootSignature> root;
                ComPtr<ID3D12PipelineState> pso;
                ComPtr<ID3D12DescriptorHeap> heap;
                D3D12_CPU_DESCRIPTOR_HANDLE srv{};
                D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu{};
                D3D12_CPU_DESCRIPTOR_HANDLE uav{};
                D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu{};
                ComPtr<ID3D12Resource> atlas;
                ComPtr<ID3D12Resource> target;
                ComPtr<ID3D12Resource> upload;
                ComPtr<ID3D12Resource> readback;
                uint8_t* upload_ptr = nullptr;
                uint8_t* readback_ptr = nullptr;
                uint32_t atlas_w = 0;
                uint32_t atlas_h = 0;
                uint32_t target_w = 0;
                uint32_t target_h = 0;
                uint64_t upload_bytes = 0;
                uint64_t readback_bytes = 0;
                // The atlas sits in COPY_DEST only until the first frame puts it
                // into the shader-read state; every later frame transitions it
                // back and forth instead of assuming its initial state.
                bool atlas_used = false;
                std::string adapter_name;
                std::string profile;

                bool Create(std::string& error);
                void Destroy();
                bool Compose(const Request& request,
                    const std::vector<TileRef>& tiles, uint8_t* dst,
                    std::string& error);
            };

            bool ComposeDevice::Create(std::string& error)
            {
                ComPtr<IDXGIFactory4> factory;
                if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                {
                    error = "no DXGI factory";
                    return false;
                }
                // The adapter hint the decode path uses is honoured here too, so
                // a machine with two cards composes on the card it decodes with.
                // Without it the first hardware adapter that takes a device wins,
                // which is the display adapter on every machine this shipped on.
                const char* hint = std::getenv("IMAGELOADER_D3D12_ADAPTER");
                ComPtr<IDXGIAdapter1> chosen;
                for (UINT index = 0;; ++index)
                {
                    ComPtr<IDXGIAdapter1> adapter;
                    if (factory->EnumAdapters1(index, &adapter) ==
                        DXGI_ERROR_NOT_FOUND)
                    {
                        break;
                    }
                    DXGI_ADAPTER_DESC1 desc{};
                    adapter->GetDesc1(&desc);
                    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
                        continue;
                    std::string name(260, '\0');
                    {
                        const int used = WideCharToMultiByte(CP_UTF8, 0,
                            desc.Description, -1, &name[0],
                            static_cast<int>(name.size()), nullptr, nullptr);
                        name.resize(used > 0 ? static_cast<size_t>(used - 1) : 0);
                    }
                    if (hint != nullptr && *hint != '\0' &&
                        name.find(hint) == std::string::npos)
                    {
                        continue;
                    }
                    if (FAILED(D3D12CreateDevice(adapter.Get(),
                            D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
                    {
                        continue;
                    }
                    chosen = adapter;
                    adapter_name = name;
                    break;
                }
                if (!device)
                {
                    error = "no D3D12 device";
                    return false;
                }

                D3D12_COMMAND_QUEUE_DESC queue_desc{};
                queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                // Close() right after Create: the list comes back in the
                // recording state, and the first Reset() on an open list fails
                // (design §7.2.6 records the same trap for the decode queue).
                if (FAILED(device->CreateCommandQueue(&queue_desc,
                        IID_PPV_ARGS(&queue))) ||
                    FAILED(device->CreateCommandAllocator(
                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                        IID_PPV_ARGS(&allocator))) ||
                    FAILED(device->CreateCommandList(0,
                        D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                        IID_PPV_ARGS(&list))) ||
                    FAILED(list->Close()) ||
                    FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                        IID_PPV_ARGS(&fence))))
                {
                    error = "command objects";
                    return false;
                }
                event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (event == nullptr)
                {
                    error = "fence event";
                    return false;
                }

                ComPtr<ID3DBlob> code;
                ComPtr<ID3DBlob> errors;
                HRESULT hr = E_FAIL;
                // cs_5_0 first: every FL 11_0 part takes it, and a driver that
                // only ships one shader model is not worth two PSOs for.
                const char* profiles[2] = {"cs_5_0", "cs_5_1"};
                for (const char* candidate : profiles)
                {
                    code.Reset();
                    errors.Reset();
                    hr = D3DCompile(kComposeShader, std::strlen(kComposeShader),
                        "view_compose.hlsl", nullptr, nullptr, "main", candidate,
                        0, 0, &code, &errors);
                    if (SUCCEEDED(hr))
                    {
                        profile = candidate;
                        break;
                    }
                }
                if (FAILED(hr))
                {
                    error = "compose shader compile failed: " + Hex(hr) +
                        (errors ? std::string(" ") +
                                static_cast<const char*>(
                                    errors->GetBufferPointer())
                                : std::string());
                    return false;
                }

                D3D12_ROOT_PARAMETER params[3]{};
                params[0].ParameterType =
                    D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[0].Constants.ShaderRegister = 0;
                params[0].Constants.Num32BitValues = 18;
                params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

                D3D12_DESCRIPTOR_RANGE srv_range{};
                srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                srv_range.NumDescriptors = 1;
                srv_range.BaseShaderRegister = 0;
                params[1].ParameterType =
                    D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[1].DescriptorTable.NumDescriptorRanges = 1;
                params[1].DescriptorTable.pDescriptorRanges = &srv_range;
                params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

                D3D12_DESCRIPTOR_RANGE uav_range{};
                uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                uav_range.NumDescriptors = 1;
                uav_range.BaseShaderRegister = 0;
                params[2].ParameterType =
                    D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[2].DescriptorTable.NumDescriptorRanges = 1;
                params[2].DescriptorTable.pDescriptorRanges = &uav_range;
                params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

                D3D12_STATIC_SAMPLER_DESC sampler{};
                sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
                sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sampler.MaxAnisotropy = 1;
                sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
                sampler.ShaderRegister = 0;
                sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                sampler.MaxLOD = D3D12_FLOAT32_MAX;

                D3D12_ROOT_SIGNATURE_DESC root_desc{};
                root_desc.NumParameters = 3;
                root_desc.pParameters = params;
                root_desc.NumStaticSamplers = 1;
                root_desc.pStaticSamplers = &sampler;
                root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

                ComPtr<ID3DBlob> root_blob;
                ComPtr<ID3DBlob> root_error;
                hr = D3D12SerializeRootSignature(&root_desc,
                    D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, &root_error);
                if (FAILED(hr) ||
                    FAILED(device->CreateRootSignature(0,
                        root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                        IID_PPV_ARGS(&root))))
                {
                    error = "root signature: " + Hex(hr) +
                        (root_error ? std::string(" ") +
                                static_cast<const char*>(
                                    root_error->GetBufferPointer())
                                    : std::string());
                    return false;
                }

                D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
                pso_desc.pRootSignature = root.Get();
                pso_desc.CS.pShaderBytecode = code->GetBufferPointer();
                pso_desc.CS.BytecodeLength = code->GetBufferSize();
                if (FAILED(device->CreateComputePipelineState(&pso_desc,
                        IID_PPV_ARGS(&pso))))
                {
                    error = "compose PSO";
                    return false;
                }

                D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
                heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                heap_desc.NumDescriptors = 2;
                heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                if (FAILED(device->CreateDescriptorHeap(&heap_desc,
                        IID_PPV_ARGS(&heap))))
                {
                    error = "descriptor heap";
                    return false;
                }
                const UINT stride =
                    device->GetDescriptorHandleIncrementSize(
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                srv = heap->GetCPUDescriptorHandleForHeapStart();
                srv_gpu = heap->GetGPUDescriptorHandleForHeapStart();
                uav = srv;
                uav.ptr += stride;
                uav_gpu = srv_gpu;
                uav_gpu.ptr += stride;
                return true;
            }

            void ComposeDevice::Destroy()
            {
                if (event != nullptr)
                {
                    CloseHandle(event);
                    event = nullptr;
                }
                if (upload && upload_ptr != nullptr)
                {
                    upload->Unmap(0, nullptr);
                    upload_ptr = nullptr;
                }
                if (readback && readback_ptr != nullptr)
                {
                    readback->Unmap(0, nullptr);
                    readback_ptr = nullptr;
                }
                readback.Reset();
                upload.Reset();
                target.Reset();
                atlas.Reset();
                heap.Reset();
                pso.Reset();
                root.Reset();
                fence.Reset();
                list.Reset();
                allocator.Reset();
                queue.Reset();
                device.Reset();
                atlas_w = atlas_h = target_w = target_h = 0;
                upload_bytes = readback_bytes = 0;
                atlas_used = false;
            }

            // Grows a texture to at least w x h. Nothing needs preserving: a
            // compose frame rewrites every texel the shader may sample.
            bool EnsureTexture(ComposeDevice& self, ComPtr<ID3D12Resource>& texture,
                uint32_t& have_w, uint32_t& have_h, uint32_t want_w,
                uint32_t want_h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                D3D12_RESOURCE_STATES initial)
            {
                if (texture && have_w >= want_w && have_h >= want_h)
                    return true;
                const uint32_t w = std::max(have_w, want_w);
                const uint32_t h = std::max(have_h, want_h);
                texture.Reset();
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                desc.Width = w;
                desc.Height = h;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.Format = format;
                desc.SampleDesc.Count = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                desc.Flags = flags;
                if (FAILED(self.device->CreateCommittedResource(&heap,
                        D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr,
                        IID_PPV_ARGS(&texture))))
                {
                    have_w = have_h = 0;
                    return false;
                }
                have_w = w;
                have_h = h;
                return true;
            }

            bool EnsureBuffer(ComposeDevice& self, ComPtr<ID3D12Resource>& buffer,
                uint64_t& have_bytes, uint64_t want_bytes,
                D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES initial,
                uint8_t** mapped, std::string& error)
            {
                if (buffer && have_bytes >= want_bytes && *mapped != nullptr)
                    return true;
                const uint64_t bytes = std::max(have_bytes, want_bytes);
                if (bytes == 0)
                    return false;
                if (buffer && *mapped != nullptr)
                {
                    buffer->Unmap(0, nullptr);
                    *mapped = nullptr;
                }
                buffer.Reset();
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = heap_type;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = bytes;
                desc.Height = 1;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.SampleDesc.Count = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(self.device->CreateCommittedResource(&heap,
                        D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr,
                        IID_PPV_ARGS(&buffer))))
                {
                    have_bytes = 0;
                    return false;
                }
                if (FAILED(buffer->Map(0, nullptr,
                        reinterpret_cast<void**>(mapped))) || *mapped == nullptr)
                {
                    buffer.Reset();
                    have_bytes = 0;
                    error = "map failed";
                    return false;
                }
                have_bytes = bytes;
                return true;
            }

            bool ComposeDevice::Compose(const Request& request,
                const std::vector<TileRef>& tiles, uint8_t* dst,
                std::string& error)
            {
                const uint32_t atr_w = request.region_width;
                const uint32_t atr_h = request.region_height;
                // The atlas footprint is exactly the region, no padding: the
                // region is tile-aligned and the tiles fetched for the view carry
                // a 2-pixel margin (RenderView's `margin`), so neither the nearest
                // sample nor a bilinear tap one pixel outside the view rect can
                // leave it. A pixel that does land outside is written as
                // transparent black by the shader, matching SampleGrid's bounds
                // test.
                if (FAILED(EnsureTexture(*this, atlas, atlas_w, atlas_h, atr_w,
                        atr_h, DXGI_FORMAT_R8G8B8A8_UNORM,
                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST)))
                {
                    error = "atlas texture";
                    return false;
                }
                if (FAILED(EnsureTexture(*this, target, target_w, target_h,
                        request.out_width, request.out_height,
                        DXGI_FORMAT_R8G8B8A8_UNORM,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
                {
                    error = "compose target";
                    return false;
                }
                // A placed footprint's RowPitch has to be a multiple of
                // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, which a region width that
                // is not a multiple of 64 pixels never gives on its own (a 3x1
                // level is 12 bytes a row). The padding is dead bytes between
                // rows; the copy still moves exactly `region_width` texels.
                const auto align_pitch = [](uint64_t bytes) {
                    return (bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
                        ~static_cast<uint64_t>(
                            D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
                };
                const uint64_t atlas_row_pitch = align_pitch(
                    static_cast<uint64_t>(atlas_w) * 4);
                if (FAILED(EnsureBuffer(*this, upload, upload_bytes,
                        atlas_row_pitch * atlas_h, D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ, &upload_ptr, error)))
                {
                    error = "upload buffer";
                    return false;
                }
                const uint64_t out_row_bytes =
                    static_cast<uint64_t>(request.out_width) * 4;
                const uint64_t out_row_pitch = align_pitch(out_row_bytes);
                if (FAILED(EnsureBuffer(*this, readback, readback_bytes,
                        out_row_pitch * request.out_height,
                        D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                        &readback_ptr, error)))
                {
                    error = "readback buffer";
                    return false;
                }

                // Stage the region image. Tiles are placed where their level
                // origin says they go, so the row pitch is the atlas width for
                // everything -- including the edge tiles, which are simply
                // smaller than the block they belong to.
                std::memset(upload_ptr, 0,
                    static_cast<size_t>(atlas_row_pitch) * atlas_h);
                uint64_t covered = 0;
                for (const TileRef& tile : tiles)
                {
                    if (tile.pixels == nullptr || tile.width == 0 ||
                        tile.height == 0)
                    {
                        error = "tile without pixels";
                        return false;
                    }
                    if (tile.x < request.region_x || tile.y < request.region_y ||
                        tile.x + tile.width >
                            request.region_x + request.region_width ||
                        tile.y + tile.height >
                            request.region_y + request.region_height)
                    {
                        error = "tile outside the atlas";
                        return false;
                    }
                    for (uint32_t row = 0; row < tile.height; ++row)
                    {
                        uint8_t* into = upload_ptr +
                            static_cast<size_t>(tile.y - request.region_y + row) *
                                atlas_row_pitch +
                            static_cast<size_t>(tile.x - request.region_x) * 4;
                        std::memcpy(into,
                            tile.pixels + static_cast<size_t>(row) * tile.stride,
                            static_cast<size_t>(tile.width) * 4);
                    }
                    covered += static_cast<uint64_t>(tile.width) * tile.height;
                }
                // Every texel the shader may read has to hold this frame's
                // pixels. A hole means a tile decode failed, and painting the
                // hole with whatever the previous frame left there would be a
                // silent corruption rather than a partial frame.
                if (covered != static_cast<uint64_t>(request.region_width) *
                        request.region_height)
                {
                    error = "atlas is not fully covered";
                    return false;
                }

                // State tracking, then the three passes in one submission: the
                // queue serialises them, so a single fence wait at the end covers
                // the upload, the dispatch and the copy-out. The probe timed them
                // with three waits and paid about 2 ms for the extra two.
                std::vector<D3D12_RESOURCE_BARRIER> barriers;
                const auto transition = [&barriers](ID3D12Resource* resource,
                                              D3D12_RESOURCE_STATES before,
                                              D3D12_RESOURCE_STATES after) {
                    if (before == after)
                        return;
                    D3D12_RESOURCE_BARRIER barrier{};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition.pResource = resource;
                    barrier.Transition.Subresource =
                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    barrier.Transition.StateBefore = before;
                    barrier.Transition.StateAfter = after;
                    barriers.push_back(barrier);
                };

                allocator->Reset();
                list->Reset(allocator.Get(), pso.Get());
                transition(atlas.Get(),
                    atlas_used ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                               : D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_COPY_DEST);
                if (!barriers.empty())
                    list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                        barriers.data());
                barriers.clear();

                D3D12_TEXTURE_COPY_LOCATION source{};
                source.pResource = upload.Get();
                source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                source.PlacedFootprint.Footprint.Format =
                    DXGI_FORMAT_R8G8B8A8_UNORM;
                source.PlacedFootprint.Footprint.Width = atr_w;
                source.PlacedFootprint.Footprint.Height = atr_h;
                source.PlacedFootprint.Footprint.Depth = 1;
                source.PlacedFootprint.Footprint.RowPitch =
                    static_cast<UINT>(atlas_row_pitch);
                D3D12_TEXTURE_COPY_LOCATION destination{};
                destination.pResource = atlas.Get();
                destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                destination.SubresourceIndex = 0;
                list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
                // A box is mandatory here: a null box means "the whole
                // subresource", which would push the region's rows through a
                // footprint the size of the atlas and scramble everything after
                // the first row (found by the probe).
                D3D12_BOX box{};
                box.left = 0;
                box.top = 0;
                box.front = 0;
                box.right = atr_w;
                box.bottom = atr_h;
                box.back = 1;
                transition(atlas.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                    barriers.data());
                barriers.clear();

                D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
                srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv_desc.Shader4ComponentMapping =
                    D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv_desc.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(atlas.Get(), &srv_desc, srv);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
                uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(target.Get(), nullptr,
                    &uav_desc, uav);

                list->SetComputeRootSignature(root.Get());
                uint32_t constants[18] = {};
                constants[0] = request.out_width;
                constants[1] = request.out_height;
                constants[2] = atr_w;
                constants[3] = atr_h;
                constants[4] = request.level_width;
                constants[5] = request.level_height;
                constants[6] = request.rotation;
                constants[7] = (request.flip_x ? 1u : 0u) |
                    (request.flip_y ? 2u : 0u);
                // Level coordinates, not atlas ones: the shader's Tap() is what
                // subtracts the region origin, and its bounds test compares the
                // sample against level_width/height. Handing it a rebased rect
                // makes it subtract the origin twice -- which zeroes the left
                // `region_x` texels of the view and shifts the rest by the same
                // amount. The bench's synthetic pattern is 256-periodic, so a
                // shift equal to a whole tile count is invisible there; a centred
                // 1920x1080 crop, whose origin is 192 px inside a tile, is what
                // exposes it.
                const float rect[4] = {
                    static_cast<float>(request.lx0),
                    static_cast<float>(request.ly0),
                    static_cast<float>(request.lw),
                    static_cast<float>(request.lh)};
                std::memcpy(&constants[8], rect, sizeof(rect));
                constants[12] = request.region_x;
                constants[13] = request.region_y;
                constants[14] = request.filter;
                // The footprint only means something to the AREA branch; the
                // other two kernels read a fixed radius out of the weights.
                const float footprint[2] = {
                    static_cast<float>(request.fw_x),
                    static_cast<float>(request.fw_y)};
                std::memcpy(&constants[15], footprint, sizeof(footprint));
                list->SetComputeRoot32BitConstants(0, 18, constants, 0);
                ID3D12DescriptorHeap* heaps[1] = {heap.Get()};
                list->SetDescriptorHeaps(1, heaps);
                list->SetComputeRootDescriptorTable(1, srv_gpu);
                list->SetComputeRootDescriptorTable(2, uav_gpu);
                list->Dispatch((request.out_width + 7) / 8,
                    (request.out_height + 7) / 8, 1);

                transition(target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                    barriers.data());
                barriers.clear();
                D3D12_TEXTURE_COPY_LOCATION frame{};
                frame.pResource = readback.Get();
                frame.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                frame.PlacedFootprint.Footprint.Format =
                    DXGI_FORMAT_R8G8B8A8_UNORM;
                frame.PlacedFootprint.Footprint.Width = request.out_width;
                frame.PlacedFootprint.Footprint.Height = request.out_height;
                frame.PlacedFootprint.Footprint.Depth = 1;
                frame.PlacedFootprint.Footprint.RowPitch =
                    static_cast<UINT>(out_row_pitch);
                D3D12_TEXTURE_COPY_LOCATION target_copy{};
                target_copy.pResource = target.Get();
                target_copy.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                target_copy.SubresourceIndex = 0;
                box.right = request.out_width;
                box.bottom = request.out_height;
                list->CopyTextureRegion(&frame, 0, 0, 0, &target_copy, &box);
                transition(target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                    barriers.data());
                barriers.clear();
                list->Close();

                ID3D12CommandList* lists[1] = {list.Get()};
                queue->ExecuteCommandLists(1, lists);
                ++fence_value;
                queue->Signal(fence.Get(), fence_value);
                if (fence->GetCompletedValue() < fence_value)
                {
                    if (FAILED(fence->SetEventOnCompletion(fence_value, event)))
                    {
                        error = "fence wait";
                        return false;
                    }
                    WaitForSingleObject(event, INFINITE);
                }
                if (device->GetDeviceRemovedReason() != S_OK)
                {
                    error = "device removed";
                    return false;
                }
                atlas_used = true;

                for (uint32_t row = 0; row < request.out_height; ++row)
                {
                    std::memcpy(dst + static_cast<size_t>(row) * request.dst_stride,
                        readback_ptr + static_cast<size_t>(row) * out_row_pitch,
                        static_cast<size_t>(out_row_bytes));
                }
                return true;
            }
#endif

            // The one state every call goes through. Held for the duration of a
            // frame: the device is a single submission queue, and two threads
            // composing at once would otherwise share its allocator and list.
            struct ComposeState
            {
                std::mutex mutex;
                bool initialised = false;
                bool available = false;
                Stats stats;
#ifdef IMAGELOADER_HAS_D3D12
                ComposeDevice device;
#endif
            };

            ComposeState& State()
            {
                static ComposeState state;
                return state;
            }
        } // namespace

        bool Enabled()
        {
            // Read per frame, not cached: two runs of the same view have to be
            // able to disagree about this switch (that is how the test compares
            // the two paths), and a getenv per viewport is nothing next to the
            // frame it decides.
            const bool on = EnvFlag("IMAGELOADER_D3D12_GPU_VIEW", true);
#ifdef IMAGELOADER_HAS_D3D12
            return on;
#else
            // A CPU build has no device to compose on, whatever the environment
            // asks for; saying so here keeps every caller on one code path.
            (void)on;
            return false;
#endif
        }

        bool Supported(const Request& request, std::string* reason)
        {
            const auto reject = [reason](const char* text) {
                if (reason != nullptr)
                    *reason = text;
                return false;
            };
            if (!Enabled())
                return reject("gpu view compose is off");
            if (request.filter != IVP_LOAD_FILTER_NEAREST &&
                request.filter != IVP_LOAD_FILTER_BILINEAR &&
                request.filter != IVP_LOAD_FILTER_AREA)
            {
                return reject("filter is not NEAREST, BILINEAR or AREA");
            }
            if (request.out_format != IVP_FORMAT_RGBA8)
                return reject("output is not RGBA8");
            if (request.tile_format != IVP_FORMAT_RGBA8)
                return reject("tiles are not RGBA8");
            if (request.out_width == 0 || request.out_height == 0 ||
                request.region_width == 0 || request.region_height == 0)
            {
                return reject("empty frame");
            }
            if (request.rotation != 0 && request.rotation != 90 &&
                request.rotation != 180 && request.rotation != 270)
            {
                return reject("unsupported rotation");
            }
            if (request.filter == IVP_LOAD_FILTER_AREA)
            {
                // SampleGrid only takes its box path for a footprint wider than
                // one pixel and no wider than 32 taps; every other shape falls
                // through to its bilinear kernel, so claiming AREA for those
                // would make the two sides disagree instead of getting faster.
                if (!(request.fw_x > 1.0 || request.fw_y > 1.0))
                    return reject("AREA footprint is not wider than one pixel");
                if (std::ceil(std::min(request.fw_x, 64.0)) > 32.0 ||
                    std::ceil(std::min(request.fw_y, 64.0)) > 32.0)
                {
                    return reject("AREA footprint is too wide for the box");
                }
            }
            if (request.region_x + request.region_width > request.level_width ||
                request.region_y + request.region_height > request.level_height)
            {
                return reject("region outside the level");
            }
            const uint64_t atlas_bytes =
                static_cast<uint64_t>(request.region_width) *
                request.region_height * 4;
            if (atlas_bytes > MaxAtlasBytes())
                return reject("region exceeds the atlas budget");
            if (reason != nullptr)
                reason->clear();
            return true;
        }

        bool WorthIt(const Request& request, uint64_t covered_bytes)
        {
            // Two transfers the CPU kernel does not pay (tiles up, frame back)
            // against the taps it does. A seven-point sweep of 1:1 windows on the
            // 4K source (0.9 / 2.1 / 3.7 / 8.3 / 14.7 / 23.0 / 33.2 MB frames)
            // fits t = 0.683 ms/MB x frame + 1.42 ms, i.e. 2.9 GB/s steady and
            // 1.4 ms of dispatch, barrier and map -- see §8.4.1. This keeps
            // 2.5 GB/s and 1.5 ms anyway: the fit's residuals run to +-1.7 ms and
            // a pessimistic rate leaves the frame on the CPU, which is the
            // harmless direction to be wrong in. The two disagree by about 15 %,
            // so a decision either side of the line is a frame that costs the
            // same both ways.
            constexpr double kTransferGbPerSec = 2.5;
            constexpr double kFixedOverheadNs = 1.5e6;
            const double out_bytes =
                static_cast<double>(request.out_width) * request.out_height * 4.0;
            const double move_ns =
                (static_cast<double>(covered_bytes) + out_bytes) /
                kTransferGbPerSec;
            // Per output pixel: 4.7 ns for NEAREST (a texel copy, 39 ms over
            // 8.3 Mpx at 1:1) and about 38 ns for BILINEAR -- 378.9 ms over the
            // same 8.3 Mpx at 1:1 on this machine, 35 ns over 4.2 Mpx (§8.4.1).
            // AREA is per tap instead of per pixel: one multiply-add plus one
            // cursor step, measured at 9-10 ns on this CPU across three whole-
            // image shrinks (4x4 and 8x8 at 4K, 4x4 at 2048). Both used to be
            // priced below their measurement on purpose -- underestimating the
            // kernel leaves the frame on the CPU, which is the harmless direction
            // to be wrong in -- but at 2.5x the real cost that stopped being
            // conservative and started declining frames the pass would have won.
            double per_pixel_ns = 4.7;
            if (request.filter == IVP_LOAD_FILTER_BILINEAR)
            {
                per_pixel_ns = 40.0;
            }
            else if (request.filter == IVP_LOAD_FILTER_AREA)
            {
                const double taps = std::max(1.0, request.fw_x) *
                    std::max(1.0, request.fw_y);
                per_pixel_ns = std::min(4096.0, taps) * 10.0;
            }
            const double cpu_ns =
                static_cast<double>(request.out_width) * request.out_height *
                per_pixel_ns;
            const double overhead_ns = kFixedOverheadNs;
            return cpu_ns > move_ns + overhead_ns;
        }

        bool Compose(const Request& request, const std::vector<TileRef>& tiles,
            uint8_t* dst, std::string& error)
        {
            ComposeState& state = State();
            std::lock_guard<std::mutex> lock(state.mutex);
#ifndef IMAGELOADER_HAS_D3D12
            (void)request;
            (void)tiles;
            (void)dst;
            error = "no D3D12 in this build";
            ++state.stats.fallbacks;
            state.stats.error = error;
            return false;
#else
            if (!state.initialised)
            {
                state.initialised = true;
                std::string init_error;
                state.available = state.device.Create(init_error);
                if (!state.available)
                {
                    state.stats.error = init_error;
                    if (StatsEnabled())
                        std::fprintf(stderr,
                            "imageloader: gpu view compose unavailable: %s\n",
                            init_error.c_str());
                }
            }
            if (!state.available)
            {
                error = state.stats.error.empty() ? "unavailable"
                                                  : state.stats.error;
                ++state.stats.fallbacks;
                return false;
            }
            const auto start = std::chrono::steady_clock::now();
            std::string compose_error;
            if (state.device.Compose(request, tiles, dst, compose_error))
            {
                const uint64_t us = Micros(start, std::chrono::steady_clock::now());
                ++state.stats.frames;
                state.stats.total_us = us;
                state.stats.atlas_bytes =
                    static_cast<uint64_t>(state.device.atlas_w) *
                        state.device.atlas_h * 4 +
                    static_cast<uint64_t>(state.device.target_w) *
                        state.device.target_h * 4 +
                    state.device.upload_bytes + state.device.readback_bytes;
                if (StatsEnabled())
                {
                    std::fprintf(stderr,
                        "imageloader: gpu view %ux%u from %ux%u atlas %ux%u "
                        "(%s, %.2f ms)\n",
                        request.out_width, request.out_height,
                        request.region_width, request.region_height,
                        state.device.atlas_w, state.device.atlas_h,
                        state.device.profile.c_str(),
                        static_cast<double>(us) / 1000.0);
                }
                return true;
            }
            // Any failure is a fallback, never an error the host sees: the CPU
            // kernel produces the frame, and the device is dropped if it is gone
            // so the next frame starts from a fresh one.
            error = compose_error;
            state.stats.error = compose_error;
            ++state.stats.fallbacks;
            if (compose_error == "device removed" ||
                state.device.device == nullptr ||
                (state.device.device &&
                    state.device.device->GetDeviceRemovedReason() != S_OK))
            {
                state.device.Destroy();
                state.initialised = false;
                state.available = false;
            }
            if (StatsEnabled())
                std::fprintf(stderr,
                    "imageloader: gpu view compose fell back: %s\n",
                    compose_error.c_str());
            return false;
#endif
        }

        Stats GetStats()
        {
            ComposeState& state = State();
            std::lock_guard<std::mutex> lock(state.mutex);
            return state.stats;
        }

        void Reset()
        {
            ComposeState& state = State();
            std::lock_guard<std::mutex> lock(state.mutex);
#ifdef IMAGELOADER_HAS_D3D12
            state.device.Destroy();
#endif
            state.initialised = false;
            state.available = false;
            state.stats = Stats{};
        }
    }
}
