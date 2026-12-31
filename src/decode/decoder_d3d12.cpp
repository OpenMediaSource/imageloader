#include "decoder_d3d12.h"

#include <windows.h>

#include <d3d12.h>
#include <d3d12video.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "av1_dxva.h"
#include "av1_parser.h"
#include "gpu_context.h"
#include "hevc_parser.h"
#include "imageloader/loader_contract.h"
#include "nv12_convert.h"
#include "pool_ledger.h"
#include "profile_catalog.h"

namespace imageloader
{
    namespace
    {
        // NV12 has a luma plane and one interleaved chroma plane; D3D12 exposes
        // them as subresources 0 and 1 of the same texture.
        constexpr UINT kPlaneCount = 2;

        template <class T>
        class Com
        {
        public:
            Com() = default;
            Com(const Com&) = delete;
            Com& operator=(const Com&) = delete;
            // Movable so the pool can keep objects in containers and hand them out
            // by move; the pointer is dropped from the source to keep ownership
            // single.
            Com(Com&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
            Com& operator=(Com&& other) noexcept
            {
                if (this != &other)
                {
                    Reset();
                    ptr_ = other.ptr_;
                    other.ptr_ = nullptr;
                }
                return *this;
            }
            ~Com()
            {
                if (ptr_ != nullptr)
                    ptr_->Release();
            }
            T** Put() { return &ptr_; }
            T* Get() const { return ptr_; }
            T* operator->() const { return ptr_; }
            void Reset()
            {
                if (ptr_ != nullptr)
                {
                    ptr_->Release();
                    ptr_ = nullptr;
                }
            }
            explicit operator bool() const { return ptr_ != nullptr; }

        private:
            T* ptr_ = nullptr;
        };

        std::string Hex(HRESULT hr)
        {
            char buffer[32] = {};
            std::snprintf(buffer, sizeof(buffer), "0x%08lx",
                static_cast<unsigned long>(hr));
            return buffer;
        }

        bool IsDeviceLost(ID3D12Device* device)
        {
            return device != nullptr && FAILED(device->GetDeviceRemovedReason());
        }


        // GUID equality without dragging in memcmp on a padded struct.
        bool SameProfile(const GUID& left, const GUID& right)
        {
            return left.Data1 == right.Data1 && left.Data2 == right.Data2 &&
                left.Data3 == right.Data3 &&
                std::memcmp(left.Data4, right.Data4, sizeof(left.Data4)) == 0;
        }

        // profile_catalog.h keeps a profile identity platform-neutral (16 bytes,
        // same field order); the descriptors want the GUID spelling.
        GUID ProfileGuid(const profile::ProfileId& id)
        {
            GUID out{};
            std::memcpy(&out, &id, sizeof(out));
            return out;
        }

        // Whether this build is willing to claim the codec at all. The switch is
        // per codec on purpose: a machine can decode HEVC and not AV1, and one
        // switch for both would either hide a working codec or advertise a
        // broken one (§7.2.2).
        bool Claimed(uint32_t codec)
        {
#ifdef IMAGELOADER_D3D12_DECODE_HEVC
            if (codec == IVP_LOAD_CODEC_HEVC)
                return true;
#endif
#ifdef IMAGELOADER_D3D12_DECODE_AV1
            if (codec == IVP_LOAD_CODEC_AV1)
                return true;
#endif
            (void)codec;
            return false;
        }

        // Everything one picture needs on the driver side, already in the shape
        // D3D12 takes it: the picture parameters as a frame argument, the
        // slice/tile table as SLICE_CONTROL, and the compressed bytes in one
        // contiguous range whose offsets match that table.
        struct Submission
        {
            uint32_t codec = IVP_LOAD_CODEC_UNKNOWN;
            const char* label = "d3d12-video";
            const void* picture = nullptr;
            size_t picture_size = 0;
            const void* slices = nullptr;
            size_t slice_bytes = 0;
            const uint8_t* bitstream = nullptr;
            size_t bitstream_size = 0;
            uint32_t coded_width = 0;
            uint32_t coded_height = 0;
            uint32_t display_width = 0;
            uint32_t display_height = 0;
        };

        // Queues and fences shared by every decode in the process. Two queues are
        // needed because a video-decode command list can decode and barrier but
        // cannot copy: the read-back goes through a COPY list on its own queue.
        //
        // Both are process-wide and every decode is serialised on `mutex`: the
        // driver does not survive two decodes in flight. Two threads submitting
        // concurrently removed the device (0x887a0006) within a few tiles even on
        // the same queue (design §7.2.4), so the overlap has to happen inside one
        // submission, not across submissions.
        // GPU-side NV12 -> RGBA (design §7.2.6). The pipeline, the uploaded Q32
        // tables and a compute queue live here; only the views are rebuilt per
        // picture, because they name that picture's surface.
        struct GpuConvertState
        {
            Com<ID3D12RootSignature> root;
            Com<ID3D12PipelineState> pso;
            Com<ID3D12Resource> tables;
            Com<ID3D12Resource> dims;
            Com<ID3D12DescriptorHeap> heap;
            Com<ID3D12CommandAllocator> allocator;
            Com<ID3D12GraphicsCommandList> list;
            Com<ID3D12Resource> target;
            uint64_t target_bytes = 0;
            // Which profile the shader compiled as ("cs_5_1" or the "cs_5_0"
            // fallback): the trace prints it, and a failure elsewhere in this file is
            // easier to judge knowing which one this device could take.
            std::string shader_profile;
            bool tried = false;
            bool ready = false;

            void Reset()
            {
                root.Reset();
                pso.Reset();
                tables.Reset();
                dims.Reset();
                heap.Reset();
                allocator.Reset();
                list.Reset();
                target.Reset();
                shader_profile.clear();
                // The target is the one piece that stays resident between frames,
                // so the ledger has to follow it out (a device that was lost takes
                // the resource with it; the ledger clamps at zero).
                if (target_bytes != 0)
                    GpuContext::Instance().ReleaseResidentBytes(target_bytes);
                target_bytes = 0;
                tried = false;
                ready = false;
            }
        };

        struct Session
        {
            std::mutex mutex;
            Com<ID3D12CommandQueue> decode_queue;
            Com<ID3D12Fence> decode_fence;
            uint64_t decode_value = 0;
            Com<ID3D12CommandQueue> copy_queue;
            Com<ID3D12Fence> copy_fence;
            uint64_t copy_value = 0;
            // A compute queue: a COPY queue cannot dispatch and a video-decode
            // queue cannot either, so the conversion needs a third queue.
            Com<ID3D12CommandQueue> convert_queue;
            Com<ID3D12Fence> convert_fence;
            uint64_t convert_value = 0;
            GpuConvertState gpu_convert;
        };

        // Queues, fences and the compute-convert state are per device: a queue
        // belongs to the card that created it, and with codecs spread over two
        // adapters (N-17c) each card needs its own decode/copy/compute triple. The
        // map is also keyed on the context generation, so a rebuilt device set
        // starts with fresh queues instead of submitting to a dead card's queue —
        // the previous single session kept the dead device's fences.
        Session& GetSession(uint32_t slot)
        {
            static std::mutex map_mutex;
            static uint64_t generation = 0;
            static std::map<uint32_t, std::unique_ptr<Session>> sessions;
            std::lock_guard<std::mutex> lock(map_mutex);
            const uint64_t current = GpuContext::Instance().Generation();
            if (current != generation)
            {
                sessions.clear();
                generation = current;
            }
            std::unique_ptr<Session>& entry = sessions[slot];
            if (!entry)
                entry.reset(new Session());
            return *entry;
        }


        // Drops this session's queues and fences, so the next EnsureSession builds
        // them on whatever device it is handed. GetSession(key) owns the lifetime
        // policy per device and generation; this only clears one slot.
        void ResetSession(Session& session)
        {
            session.decode_queue.Reset();
            session.decode_fence.Reset();
            session.decode_value = 0;
            session.copy_queue.Reset();
            session.copy_fence.Reset();
            session.copy_value = 0;
            session.convert_queue.Reset();
            session.convert_fence.Reset();
            session.convert_value = 0;
            session.gpu_convert.Reset();
        }

        bool CreateQueue(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type,
            Com<ID3D12CommandQueue>& queue, Com<ID3D12Fence>& fence,
            const char* label, std::string& error)
        {
            D3D12_COMMAND_QUEUE_DESC desc{};
            desc.Type = type;
            desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
            const HRESULT queue_hr = device->CreateCommandQueue(&desc,
                __uuidof(ID3D12CommandQueue),
                reinterpret_cast<void**>(queue.Put()));
            if (FAILED(queue_hr))
            {
                error = std::string("d3d12-video: ") + label +
                    " queue creation failed " + Hex(queue_hr);
                return false;
            }
            const HRESULT fence_hr = device->CreateFence(0,
                D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                reinterpret_cast<void**>(fence.Put()));
            if (FAILED(fence_hr))
            {
                error = std::string("d3d12-video: ") + label +
                    " fence creation failed " + Hex(fence_hr);
                return false;
            }
            return true;
        }

        bool EnsureSession(Session& session, ID3D12Device* device,
            std::string& error)
        {
            if (session.decode_queue && session.decode_fence &&
                session.copy_queue && session.copy_fence &&
                session.convert_queue && session.convert_fence)
                return true;
            ResetSession(session);
            if (!CreateQueue(device, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE,
                    session.decode_queue, session.decode_fence, "decode", error))
            {
                ResetSession(session);
                return false;
            }
            if (!CreateQueue(device, D3D12_COMMAND_LIST_TYPE_COPY,
                    session.copy_queue, session.copy_fence, "copy", error))
            {
                ResetSession(session);
                return false;
            }
            // A compute queue is created even when the GPU conversion ends up
            // unavailable: the queue is cheap and every decode needs the session
            // to look identical, otherwise one failed path would keep resetting.
            if (!CreateQueue(device, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                    session.convert_queue, session.convert_fence, "compute", error))
            {
                ResetSession(session);
                return false;
            }
            session.decode_value = 0;
            session.copy_value = 0;
            session.convert_value = 0;
            return true;
        }

        bool WaitForQueue(Session& session, std::string& error)
        {
            const uint64_t value = ++session.decode_value;
            HRESULT hr = session.decode_queue->Signal(session.decode_fence.Get(),
                value);
            if (FAILED(hr))
            {
                error = "d3d12-video: fence signal failed " + Hex(hr);
                return false;
            }
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event == nullptr)
            {
                error = "d3d12-video: CreateEvent failed";
                return false;
            }
            hr = session.decode_fence->SetEventOnCompletion(value, event);
            if (FAILED(hr))
            {
                CloseHandle(event);
                error = "d3d12-video: SetEventOnCompletion failed " + Hex(hr);
                return false;
            }
            const DWORD waited = WaitForSingleObject(event, 20000);
            CloseHandle(event);
            if (waited != WAIT_OBJECT_0)
            {
                error = "d3d12-video: the decode queue did not finish in time";
                return false;
            }
            return true;
        }

        // ---- NV12 -> RGBA on the GPU (design §7.2.6) ------------------------
        //
        // The read-back is priced per texel, not per byte: on UHD 630 a 4K NV12
        // frame comes back at 0.44 GB/s (27.5 ms), while the same frame as RGBA
        // comes back at 2.3 GB/s (13.8 ms). Converting on the GPU therefore pays
        // twice over: a faster read-back and no 25 ms CPU pass.
        //
        // Byte-exactness is a hard requirement (decode_test compares the hardware
        // path against the software path with zero tolerance), so the shader is
        // the CPU's Q32 arithmetic and nothing else: the five tables are uploaded
        // as (low, high) pairs, sums use a 32-bit add with carry, and the final
        // byte is the same `(v * 65535 + 2^31) >> 40`. No floating point appears
        // here on purpose - coarser 32-bit forms (Q14, Q30) flip samples that sit
        // 4e-8 from a rounding boundary, and FXC lowers `round()` on a double
        // through float32, so a double shader is not the same shader.
        const char kNv12GpuShader[] = R"(
cbuffer Dims : register(b0)
{
    uint gWidth;
    uint gHeight;
};

Texture2D<float> luma : register(t0);
Texture2D<float2> chroma : register(t1);
ByteAddressBuffer tables : register(t2);
RWByteAddressBuffer outRgba : register(u0);

// Five tables of 256 signed 64-bit values, stored as (low, high).
uint2 Entry(uint table, uint sample)
{
    return tables.Load2((table * 256u + sample) * 8u);
}

uint2 AddSigned(uint2 a, uint2 b)
{
    uint2 r;
    r.x = a.x + b.x;
    r.y = a.y + b.y + (r.x < a.x ? 1u : 0u);
    return r;
}

uint2 Negate(uint2 a)
{
    uint2 r;
    r.x = ~a.x + 1u;
    r.y = ~a.y + (r.x == 0u ? 1u : 0u);
    return r;
}

// floor((value * 65535 + 2^31) / 2^40) in 32-bit steps. The product never
// exceeds 48 bits and the result is the top eight of those.
uint ByteFromQ32(uint2 v)
{
    if ((int)v.y < 0) return 0u;
    if (v.y > 0u) return 255u;
    uint lo = v.x;
    uint high16 = lo >> 16;
    uint low = (lo & 0xffffu) << 16;
    uint productLo = low - lo;
    uint productHi = high16 - (low < lo ? 1u : 0u);
    uint biased = productLo + 0x80000000u;
    return (productHi + (biased < productLo ? 1u : 0u)) >> 8;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gWidth || id.y >= gHeight)
        return;
    uint y = (uint)(luma.Load(int3(id.xy, 0)) * 255.0 + 0.5);
    float2 cc = chroma.Load(int3(id.xy >> 1, 0));
    uint cb = (uint)(cc.x * 255.0 + 0.5);
    uint cr = (uint)(cc.y * 255.0 + 0.5);

    uint2 l = Entry(0, y);
    uint r = ByteFromQ32(AddSigned(l, Entry(1, cr)));
    uint g = ByteFromQ32(
        AddSigned(AddSigned(l, Negate(Entry(2, cb))), Negate(Entry(3, cr))));
    uint b = ByteFromQ32(AddSigned(l, Entry(4, cb)));
    outRgba.Store((id.y * gWidth + id.x) * 4, r | (g << 8) | (b << 16) | 0xff000000u);
}
)";

        // Per-block stage timings for `IMAGELOADER_D3D12_TRACE` builds: the same
        // instrument the pool and Q32 work were measured with, kept behind an
        // environment variable because it costs a clock read per stage.
        struct StageTrace
        {
            mutable std::chrono::steady_clock::time_point at;
            StageTrace() : at(std::chrono::steady_clock::now()) {}
            // Milliseconds since the previous lap (the first one: since the trace
            // was started), so every printed line is one stage on its own.
            double Lap() const
            {
                const auto now = std::chrono::steady_clock::now();
                const double ms = std::chrono::duration<double, std::milli>(
                    now - at).count();
                at = now;
                return ms;
            }
        };

        bool StageTraceOn()
        {
            static const bool on = []() {
                const char* text = std::getenv("IMAGELOADER_D3D12_TRACE");
                return text != nullptr && std::strcmp(text, "0") != 0;
            }();
            return on;
        }

        void StageTraceSay(const char* stage, double ms)
        {
            if (StageTraceOn())
                std::fprintf(stderr, "[trace] %-16s %6.2f ms\n", stage, ms);
        }

        // `IMAGELOADER_D3D12_GPU_CONVERT=0` keeps the CPU path reachable for A/B
        // measurement, the same way the pool switch does.
        bool GpuConvertEnabled()
        {
            static const bool enabled = []() {
                const char* text = std::getenv("IMAGELOADER_D3D12_GPU_CONVERT");
                return text == nullptr || std::strcmp(text, "0") != 0;
            }();
            return enabled;
        }

        bool CreateUploadBuffer(ID3D12Device* device, uint64_t bytes,
            Com<ID3D12Resource>& out, std::string& error)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heap.CreationNodeMask = 1;
            heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            const HRESULT hr = device->CreateCommittedResource(&heap,
                D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, __uuidof(ID3D12Resource),
                reinterpret_cast<void**>(out.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert upload buffer creation failed " +
                    Hex(hr);
                return false;
            }
            return true;
        }

        // A compute shader profile is also a hardware requirement, not just syntax:
        // `cs_5_1` needs D3D feature level 11_1, and an 11_0 card (Maxwell, Haswell)
        // refuses it even though this shader only does 32-bit integer math that 5_0
        // already has. So the profile is picked from what the device reports, and
        // the other one is tried if the preferred one fails to compile (§7.2.6).
        // Which profile the device can take, straight from the device: `cs_5_1`
        // is the nominally better one and `cs_5_0` the one an 11_0 part reports.
        std::string DeviceComputeProfile(ID3D12Device* device)
        {
            D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
            const D3D_FEATURE_LEVEL wanted[] = {D3D_FEATURE_LEVEL_11_1};
            levels.NumFeatureLevels = 1;
            levels.pFeatureLevelsRequested = wanted;
            levels.MaxSupportedFeatureLevel = D3D_FEATURE_LEVEL_11_0;
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                    &levels, sizeof(levels))) &&
                levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_11_1)
                return "cs_5_1";
            return "cs_5_0";
        }

        // `IMAGELOADER_D3D12_GPU_PROFILE=cs_5_0|cs_5_1` pins which profile is tried
        // first. Drivers exist that accept both, and the two are byte-identical
        // where they both compile, so only an override makes "prefer the other one"
        // reachable in a real decode instead of waiting for a part that refuses.
        // Anything else keeps the device's own preference and says so once.
        std::string PreferredComputeProfile(ID3D12Device* device)
        {
            const std::string by_device = DeviceComputeProfile(device);
            const char* text = std::getenv("IMAGELOADER_D3D12_GPU_PROFILE");
            if (text == nullptr || text[0] == '\0')
                return by_device;
            const std::string wanted(text);
            if (wanted == "cs_5_0" || wanted == "cs_5_1")
                return wanted;
            std::fprintf(stderr, "[warn] IMAGELOADER_D3D12_GPU_PROFILE=%s is not "
                "cs_5_0 or cs_5_1; keeping %s\n", text, by_device.c_str());
            return by_device;
        }

        HRESULT CompileConvertShader(const std::string& profile, ID3DBlob** code,
            ID3DBlob** diagnostics)
        {
            return D3DCompile(kNv12GpuShader, sizeof(kNv12GpuShader) - 1, nullptr,
                nullptr, nullptr, "main", profile.c_str(), 0, 0, code, diagnostics);
        }

        // Built once per device: a driver without raw UAVs, a shader that fails to
        // compile or a missing d3dcompiler all land here, leave `ready` false and
        // send every later decode down the CPU path with one warning.
        bool EnsureGpuConvert(ID3D12Device* device, GpuConvertState& state,
            std::string& error)
        {
            if (state.tried)
                return state.ready;
            state.tried = true;

            ID3DBlob* code = nullptr;
            ID3DBlob* compile_error = nullptr;
            std::string profile = PreferredComputeProfile(device);
            HRESULT compile_hr = CompileConvertShader(profile, &code, &compile_error);
            if (FAILED(compile_hr))
            {
                const std::string fallback =
                    profile == "cs_5_1" ? "cs_5_0" : "cs_5_1";
                if (compile_error != nullptr)
                {
                    compile_error->Release();
                    compile_error = nullptr;
                }
                compile_hr = CompileConvertShader(fallback, &code, &compile_error);
                if (SUCCEEDED(compile_hr))
                    profile = fallback;
            }
            if (FAILED(compile_hr))
            {
                error = std::string("d3d12-video: the GPU convert shader failed to "
                    "compile (cs_5_0 and cs_5_1): ") + (compile_error
                        ? static_cast<const char*>(compile_error->GetBufferPointer())
                        : Hex(compile_hr));
                if (compile_error)
                    compile_error->Release();
                return false;
            }
            if (compile_error)
                compile_error->Release();
            state.shader_profile = profile;
            if (StageTraceOn())
                std::fprintf(stderr, "[trace] gpu convert shader: %s\n",
                    profile.c_str());

            D3D12_DESCRIPTOR_RANGE srv_range{};
            srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv_range.NumDescriptors = 3;  // luma, chroma, tables
            srv_range.BaseShaderRegister = 0;
            D3D12_DESCRIPTOR_RANGE uav_range{};
            uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uav_range.NumDescriptors = 1;
            uav_range.BaseShaderRegister = 0;
            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[0].DescriptorTable.NumDescriptorRanges = 1;
            params[0].DescriptorTable.pDescriptorRanges = &srv_range;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &uav_range;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[2].Descriptor.ShaderRegister = 0;
            D3D12_ROOT_SIGNATURE_DESC signature{};
            signature.NumParameters = 3;
            signature.pParameters = params;
            ID3DBlob* signature_blob = nullptr;
            ID3DBlob* signature_error = nullptr;
            const HRESULT signature_hr = D3D12SerializeRootSignature(&signature,
                D3D_ROOT_SIGNATURE_VERSION_1, &signature_blob, &signature_error);
            if (FAILED(signature_hr))
            {
                error = "d3d12-video: the GPU convert root signature failed " +
                    Hex(signature_hr);
                if (signature_error)
                    signature_error->Release();
                code->Release();
                return false;
            }
            if (signature_error)
                signature_error->Release();
            HRESULT hr = device->CreateRootSignature(0,
                signature_blob->GetBufferPointer(), signature_blob->GetBufferSize(),
                __uuidof(ID3D12RootSignature),
                reinterpret_cast<void**>(state.root.Put()));
            signature_blob->Release();
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert root signature creation failed " +
                    Hex(hr);
                code->Release();
                return false;
            }

            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
            pipeline.pRootSignature = state.root.Get();
            pipeline.CS.pShaderBytecode = code->GetBufferPointer();
            pipeline.CS.BytecodeLength = code->GetBufferSize();
            hr = device->CreateComputePipelineState(&pipeline,
                __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(state.pso.Put()));
            code->Release();
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert pipeline creation failed " + Hex(hr);
                return false;
            }

            // The tables are the CPU's own integers: whoever changes
            // ConvertNv12ToRgba's rounding changes this pass with it.
            constexpr uint64_t kTablesBytes = 5ull * 256ull * 8ull;
            if (!CreateUploadBuffer(device, kTablesBytes, state.tables, error))
                return false;
            int64_t tables[5][256];
            CopyNv12Q32Tables(tables);
            void* mapped = nullptr;
            hr = state.tables->Map(0, nullptr, &mapped);
            if (FAILED(hr))
            {
                error = "d3d12-video: mapping the GPU convert tables failed " + Hex(hr);
                return false;
            }
            for (int table = 0; table < 5; ++table)
            {
                std::memcpy(static_cast<uint8_t*>(mapped) + table * 256 * 8,
                    tables[table], 256 * 8);
            }
            state.tables->Unmap(0, nullptr);

            if (!CreateUploadBuffer(device, 256, state.dims, error))
                return false;

            D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
            heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heap_desc.NumDescriptors = 4;
            heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = device->CreateDescriptorHeap(&heap_desc,
                __uuidof(ID3D12DescriptorHeap),
                reinterpret_cast<void**>(state.heap.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert descriptor heap failed " + Hex(hr);
                return false;
            }

            hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                __uuidof(ID3D12CommandAllocator),
                reinterpret_cast<void**>(state.allocator.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert allocator creation failed " + Hex(hr);
                return false;
            }
            hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                state.allocator.Get(), nullptr,
                __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(state.list.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert command list creation failed " +
                    Hex(hr);
                return false;
            }
            // CreateCommandList leaves the new list recording, and an open list
            // keeps its allocator busy, so the first Reset would fail with E_FAIL.
            // Closing the empty list hands the allocator back before any use.
            hr = state.list->Close();
            if (FAILED(hr))
            {
                error = "d3d12-video: closing the GPU convert list failed " + Hex(hr);
                return false;
            }

            state.ready = true;
            return true;
        }

        // Converts one decoded surface into `readback` (already at least
        // width * height * 4 bytes) and waits for the compute queue. The surface
        // enters and leaves in COMMON, the state the decode list hands over.
        bool ConvertOnGpu(ID3D12Device* device, Session& session,
            ID3D12Resource* surface, ID3D12Resource* readback, uint32_t width,
            uint32_t height, std::string& error)
        {
            GpuConvertState& state = session.gpu_convert;
            const StageTrace trace;
            if (!EnsureGpuConvert(device, state, error))
                return false;

            const uint64_t bytes = static_cast<uint64_t>(width) * height * 4;
            if (!state.target || state.target_bytes < bytes)
            {
                state.target.Reset();
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
                heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
                heap.CreationNodeMask = 1;
                heap.VisibleNodeMask = 1;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = bytes;
                desc.Height = 1;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.SampleDesc.Count = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                const HRESULT hr = device->CreateCommittedResource(&heap,
                    D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    __uuidof(ID3D12Resource),
                    reinterpret_cast<void**>(state.target.Put()));
                if (FAILED(hr))
                {
                    error = "d3d12-video: GPU convert target creation failed " +
                        Hex(hr);
                    return false;
                }
                state.target_bytes = bytes;
                GpuContext::Instance().AddResidentBytes(bytes);
            }

            void* mapped_dims = nullptr;
            HRESULT hr = state.dims->Map(0, nullptr, &mapped_dims);
            if (FAILED(hr))
            {
                error = "d3d12-video: mapping the GPU convert dims failed " + Hex(hr);
                return false;
            }
            uint32_t* dims = static_cast<uint32_t*>(mapped_dims);
            dims[0] = width;
            dims[1] = height;
            state.dims->Unmap(0, nullptr);

            const UINT increment = device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu =
                state.heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_SHADER_RESOURCE_VIEW_DESC luma{};
            luma.Format = DXGI_FORMAT_R8_UNORM;
            luma.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            luma.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            luma.Texture2D.MipLevels = 1;
            // Planar views name the plane format, not the container: an SRV that
            // says NV12 is rejected and takes the device with it.
            device->CreateShaderResourceView(surface, &luma, cpu);
            D3D12_SHADER_RESOURCE_VIEW_DESC chroma = luma;
            chroma.Format = DXGI_FORMAT_R8G8_UNORM;
            chroma.Texture2D.PlaneSlice = 1;
            cpu.ptr += increment;
            device->CreateShaderResourceView(surface, &chroma, cpu);
            D3D12_SHADER_RESOURCE_VIEW_DESC tables_view{};
            tables_view.Format = DXGI_FORMAT_R32_TYPELESS;
            tables_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            tables_view.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            tables_view.Buffer.NumElements = 5 * 256 * 2;
            tables_view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            cpu.ptr += increment;
            device->CreateShaderResourceView(state.tables.Get(), &tables_view, cpu);
            D3D12_UNORDERED_ACCESS_VIEW_DESC target_view{};
            target_view.Format = DXGI_FORMAT_R32_TYPELESS;
            target_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            target_view.Buffer.NumElements = static_cast<UINT>(bytes / 4);
            target_view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            cpu.ptr += increment;
            device->CreateUnorderedAccessView(state.target.Get(), nullptr,
                &target_view, cpu);
            StageTraceSay("convert-setup", trace.Lap());

            hr = state.allocator->Reset();
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert allocator reset failed " + Hex(hr);
                return false;
            }
            hr = state.list->Reset(state.allocator.Get(), state.pso.Get());
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert list reset failed " + Hex(hr);
                return false;
            }
            ID3D12GraphicsCommandList* list = state.list.Get();
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = surface;
            barrier.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter =
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            list->ResourceBarrier(1, &barrier);

            ID3D12DescriptorHeap* heaps[] = {state.heap.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetComputeRootSignature(state.root.Get());
            list->SetPipelineState(state.pso.Get());
            D3D12_GPU_DESCRIPTOR_HANDLE gpu =
                state.heap->GetGPUDescriptorHandleForHeapStart();
            list->SetComputeRootDescriptorTable(0, gpu);
            gpu.ptr += increment * 3;
            list->SetComputeRootDescriptorTable(1, gpu);
            list->SetComputeRootConstantBufferView(2,
                state.dims->GetGPUVirtualAddress());
            list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

            D3D12_RESOURCE_BARRIER to_copy{};
            to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_copy.Transition.pResource = state.target.Get();
            to_copy.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &to_copy);
            list->CopyBufferRegion(readback, 0, state.target.Get(), 0, bytes);
            // Back to the state the next picture's dispatch expects.
            to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            list->ResourceBarrier(1, &to_copy);

            barrier.Transition.StateBefore =
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &barrier);

            hr = list->Close();
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert list close failed " + Hex(hr);
                return false;
            }
            ID3D12CommandList* lists[] = {list};
            session.convert_queue->ExecuteCommandLists(1, lists);
            const uint64_t value = ++session.convert_value;
            hr = session.convert_queue->Signal(session.convert_fence.Get(), value);
            if (FAILED(hr))
            {
                error = "d3d12-video: GPU convert fence signal failed " + Hex(hr);
                return false;
            }
            StageTraceSay("convert-record", trace.Lap());
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event == nullptr)
            {
                error = "d3d12-video: CreateEvent failed";
                return false;
            }
            hr = session.convert_fence->SetEventOnCompletion(value, event);
            if (FAILED(hr))
            {
                CloseHandle(event);
                error = "d3d12-video: GPU convert fence wait failed " + Hex(hr);
                return false;
            }
            const DWORD waited = WaitForSingleObject(event, 20000);
            CloseHandle(event);
            if (waited != WAIT_OBJECT_0)
            {
                error = "d3d12-video: the GPU convert queue did not finish in time";
                return false;
            }
            StageTraceSay("convert-wait", trace.Lap());
            return true;
        }

        // The all-zero-surface signature in RGBA: luma 0 with neutral chroma
        // converts to solid (0, 83, 0), which no real picture starts with.
        bool IsZeroSurfaceRgba(const uint8_t* rgba, uint64_t bytes)
        {
            for (uint64_t i = 0; i + 3 < bytes; i += 4)
            {
                if (rgba[i] != 0 || rgba[i + 1] != 83 || rgba[i + 2] != 0)
                    return false;
            }
            return true;
        }

        // A video-decode command list can decode and barrier but cannot copy, so
        // the read-back is recorded on a COPY list of its own. The decode list
        // leaves the surface in COMMON, which is what this list transitions from.
        // Multiplanar formats are copied one plane at a time, mirroring the
        // per-plane footprints the device reports for the staging buffer.
        bool CopyToReadback(ID3D12Device* device, Session& session,
            ID3D12Resource* output, ID3D12Resource* readback,
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
            std::string& error)
        {
            Com<ID3D12CommandAllocator> allocator;
            HRESULT hr = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator),
                reinterpret_cast<void**>(allocator.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: copy allocator creation failed " + Hex(hr);
                return false;
            }
            Com<ID3D12GraphicsCommandList> list;
            hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
                allocator.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(list.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: copy command list creation failed " +
                    Hex(hr);
                return false;
            }

            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition.pResource = output;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &barrier);

            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = output;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            for (UINT plane = 0; plane < kPlaneCount; ++plane)
            {
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = readback;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint = layouts[plane];
                src.SubresourceIndex = plane;
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }

            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &barrier);

            hr = list->Close();
            if (FAILED(hr))
            {
                error = "d3d12-video: copy list close failed " + Hex(hr);
                return false;
            }
            ID3D12CommandList* lists[] = {list.Get()};
            session.copy_queue->ExecuteCommandLists(1, lists);
            const uint64_t value = ++session.copy_value;
            hr = session.copy_queue->Signal(session.copy_fence.Get(), value);
            if (FAILED(hr))
            {
                error = "d3d12-video: copy fence signal failed " + Hex(hr);
                return false;
            }
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event == nullptr)
            {
                error = "d3d12-video: CreateEvent failed";
                return false;
            }
            hr = session.copy_fence->SetEventOnCompletion(value, event);
            if (FAILED(hr))
            {
                CloseHandle(event);
                error = "d3d12-video: copy fence wait registration failed " +
                    Hex(hr);
                return false;
            }
            const DWORD waited = WaitForSingleObject(event, 20000);
            CloseHandle(event);
            if (waited != WAIT_OBJECT_0)
            {
                error = "d3d12-video: the copy queue did not finish in time";
                return false;
            }
            return true;
        }

        bool CreateBuffer(ID3D12Device* device, uint64_t size,
            D3D12_HEAP_TYPE heap_type, Com<ID3D12Resource>& out,
            std::string& error)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = heap_type;
            heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heap.CreationNodeMask = 1;
            heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Alignment = 0;
            desc.Width = size;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            // D3D12 fixes the initial state per heap: upload buffers must start in
            // GENERIC_READ, read-back buffers in COPY_DEST. Anything else is
            // rejected with E_INVALIDARG.
            const D3D12_RESOURCE_STATES initial_state =
                heap_type == D3D12_HEAP_TYPE_READBACK
                ? D3D12_RESOURCE_STATE_COPY_DEST
                : D3D12_RESOURCE_STATE_GENERIC_READ;
            const HRESULT hr = device->CreateCommittedResource(&heap,
                D3D12_HEAP_FLAG_NONE, &desc, initial_state,
                nullptr, __uuidof(ID3D12Resource),
                reinterpret_cast<void**>(out.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: CreateCommittedResource(" +
                    std::to_string(size) + " B) failed " + Hex(hr);
                return false;
            }
            return true;
        }

        // A picture-sized NV12 surface: the only output format this backend reads
        // back (a 10-bit stream would need P010, which is not claimed).
        bool CreateOutputSurface(ID3D12Device* device, uint32_t width,
            uint32_t height, Com<ID3D12Resource>& out, std::string& error)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heap.CreationNodeMask = 1;
            heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Alignment = 0;
            desc.Width = width;
            desc.Height = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            // No DECODE_REFERENCE_ONLY: the surface is read back, not kept for a
            // later picture.
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            const HRESULT hr = device->CreateCommittedResource(&heap,
                D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                __uuidof(ID3D12Resource),
                reinterpret_cast<void**>(out.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: CreateCommittedResource(NV12 " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    ") failed " + Hex(hr);
                return false;
            }
            return true;
        }

        // ---- resident pool (P1-4b, design §9) ------------------------------
        //
        // On UHD 630 a tile decode costs 13~19 ms of *fixed* work before any pixel
        // is decoded: CreateVideoDecoder, CreateVideoDecoderHeap, the NV12
        // surface, the read-back buffer and the command objects are all created
        // and torn down per block (measured 128x72: 13.5 ms vs libde265 0.9 ms;
        // 256x144: 20.7 vs 2.1; 1024x576: 31.1 vs 18.5; only 4K wins, 191.6 vs
        // 224.7). None of these objects is picture-specific, so a decode takes
        // them from a pool and hands them back when it is done.
        //
        // The pool is process-wide (one context), keyed on the device slot plus the
        // object's own identity so an object a lost device — or another card —
        // handed out is never reused (N-17c: two cards can enumerate the same
        // profile), keyed on the device generation for the whole set, and bounded
        // by two independent byte budgets (P1-4b):
        //
        //   device   decoder pairs, NV12 surfaces, command pairs — the working set
        //   staging  read-back and upload buffers — the transfer path
        //
        // One shared cap made them compete: a 4K read-back is 33 MB, so it ate half
        // of the 64 MiB budget and the working set sat at 60/64, one block away
        // from evicting the surface it belonged to. `IMAGELOADER_D3D12_POOL_MB`
        // overrides the device book (`0` disables pooling, which is how the
        // pre-pool behaviour stays reachable for A/B measurement) and
        // `IMAGELOADER_D3D12_STAGING_MB` the staging book (`0` never keeps a
        // buffer; the defaults are 64 MiB each). A reused buffer must also be
        // within 2× the request, so a 4K read-back is not pinned by 1080p traffic.
        // The decoder heap keeps one picture buffer (MaxDecodePictureBufferCount)
        // plus driver work space; the surface is counted separately, so this is
        // the heap's own footprint at roughly one NV12 picture plus slack.
        constexpr uint64_t kDecoderHeapSlack = 1024ull * 1024ull;

        struct PooledDecoderPair
        {
            // The device slot that created the pair: with codecs spread over more
            // than one adapter (N-17c) the same profile exists on each, and an
            // object can only ever go back to the card it came from.
            uint32_t device = 0;
            GUID profile{};
            uint32_t width = 0;
            uint32_t height = 0;
            uint64_t bytes = 0;
            Com<ID3D12VideoDecoder> decoder;
            Com<ID3D12VideoDecoderHeap> heap;
        };

        struct PooledSurface
        {
            uint32_t device = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            uint64_t bytes = 0;
            Com<ID3D12Resource> resource;
        };

        struct PooledBuffer
        {
            uint32_t device = 0;
            uint64_t bytes = 0;
            D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
            Com<ID3D12Resource> resource;
        };

        // The video-decode allocator and its list, which a decode rebuilds every
        // block: creating them costs 8~9 ms at 4K (§7.2.4), more than the decode
        // itself. Both are driver objects with no pixel memory of their own, so
        // they are charged the same slack as a decoder heap.
        struct PooledCommandPair
        {
            uint32_t device = 0;
            uint64_t bytes = 0;
            Com<ID3D12CommandAllocator> allocator;
            Com<ID3D12VideoDecodeCommandList> list;
        };

        uint64_t Nv12Bytes(uint32_t width, uint32_t height)
        {
            return static_cast<uint64_t>(width) * height * 3 / 2;
        }

        // D3D12 spells a profile as a GUID; the ledger keys on the catalog's 16-byte
        // identity so that unit stays free of guiddef.h.
        profile::ProfileId ToProfileId(const GUID& id)
        {
            profile::ProfileId out{};
            static_assert(sizeof(out) == sizeof(GUID),
                "a profile identity is the same 16 bytes either way");
            std::memcpy(&out, &id, sizeof(out));
            return out;
        }

        pool::Key DecoderKey(uint32_t device, const GUID& profile, uint32_t width,
            uint32_t height)
        {
            pool::Key key;
            key.kind = pool::Kind::Decoder;
            key.device = device;
            key.width = width;
            key.height = height;
            key.profile = ToProfileId(profile);
            key.has_profile = true;
            return key;
        }

        pool::Key SurfaceKey(uint32_t device, uint32_t width, uint32_t height)
        {
            pool::Key key;
            key.kind = pool::Kind::Surface;
            key.device = device;
            key.width = width;
            key.height = height;
            return key;
        }

        pool::Key BufferKey(uint32_t device, uint64_t bytes, D3D12_HEAP_TYPE heap)
        {
            pool::Key key;
            key.kind = pool::Kind::Buffer;
            key.device = device;
            key.bytes = bytes;
            key.heap = static_cast<uint32_t>(heap);
            return key;
        }

        pool::Key CommandKey(uint32_t device)
        {
            pool::Key key;
            key.kind = pool::Kind::Command;
            key.device = device;
            return key;
        }

        // Exact-key reuse, release-order eviction. A decode asks for the same
        // geometry over and over (one tile shape per pyramid level), so the hit
        // rate does not need a smarter policy; keeping the bookkeeping obviously
        // correct matters more than the last few percent.
        //
        // The bookkeeping itself is `pool::Ledger` (src/decode/pool_ledger.*): which
        // kinds exist, how a request matches a slot, what the byte budget still
        // holds, and when a device change invalidates everything. That unit has no
        // D3D header in it, so those rules are assertable on a machine with no
        // device (design §7.2.6). This class owns only the objects: one id-keyed map
        // per kind, plus the translation of ledger verdicts into COM and GpuContext
        // calls.
        class ResidentPool
        {
        public:
            static ResidentPool& Instance()
            {
                static ResidentPool pool;
                return pool;
            }

            uint64_t Budget()
            {
                std::lock_guard<std::mutex> lock(mutex_);
                return ledger_.Budget();
            }

            bool AcquireDecoderPair(uint32_t device, ID3D12VideoDevice* video,
                const GUID& profile, uint32_t width, uint32_t height,
                PooledDecoderPair& out, std::string& error)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    std::vector<pool::Slot> drop;
                    pool::Slot taken;
                    ledger_.Sync(GpuContext::Instance().Generation(), drop);
                    if (ledger_.Take(DecoderKey(device, profile, width, height),
                            &taken) != 0 &&
                        TakeObject(decoders_, taken.id, out))
                    {
                        // A pooled object stops being resident the moment a decode
                        // borrows it: the in-flight counter covers it from here on.
                        GpuContext::Instance().ReleaseResidentBytes(out.bytes);
                        GpuContext::Instance().NotePoolHit();
                        Drop(drop);
                        return true;
                    }
                    if (taken.id != 0)
                        GpuContext::Instance().ReleaseResidentBytes(taken.bytes);
                    Drop(drop);
                }
                GpuContext::Instance().NotePoolMiss();

                D3D12_VIDEO_DECODER_DESC decoder_desc{};
                decoder_desc.NodeMask = 0;
                decoder_desc.Configuration.DecodeProfile = profile;
                decoder_desc.Configuration.BitstreamEncryption =
                    D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
                decoder_desc.Configuration.InterlaceType =
                    D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
                HRESULT hr = video->CreateVideoDecoder(&decoder_desc,
                    __uuidof(ID3D12VideoDecoder),
                    reinterpret_cast<void**>(out.decoder.Put()));
                if (FAILED(hr))
                {
                    error = "d3d12-video: CreateVideoDecoder failed " + Hex(hr);
                    return false;
                }

                D3D12_VIDEO_DECODER_HEAP_DESC heap_desc{};
                heap_desc.NodeMask = 0;
                heap_desc.Configuration.DecodeProfile = profile;
                heap_desc.Configuration.BitstreamEncryption =
                    D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
                heap_desc.Configuration.InterlaceType =
                    D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
                heap_desc.DecodeWidth = width;
                heap_desc.DecodeHeight = height;
                heap_desc.Format = DXGI_FORMAT_NV12;
                heap_desc.FrameRate.Numerator = 30;
                heap_desc.FrameRate.Denominator = 1;
                heap_desc.BitRate = 0;
                // A still decodes against no reference, so one picture buffer is all
                // the display order needs.
                heap_desc.MaxDecodePictureBufferCount = 1;
                hr = video->CreateVideoDecoderHeap(&heap_desc,
                    __uuidof(ID3D12VideoDecoderHeap),
                    reinterpret_cast<void**>(out.heap.Put()));
                if (FAILED(hr))
                {
                    error = "d3d12-video: CreateVideoDecoderHeap failed " + Hex(hr);
                    return false;
                }
                out.device = device;
                out.profile = profile;
                out.width = width;
                out.height = height;
                out.bytes = Nv12Bytes(width, height) + kDecoderHeapSlack;
                return true;
            }

            void ReleaseDecoderPair(PooledDecoderPair& item)
            {
                if (!item.decoder || !item.heap)
                    return;
                const pool::Key key = DecoderKey(item.device, item.profile,
                    item.width, item.height);
                const uint64_t bytes = item.bytes;
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<pool::Slot> drop;
                ledger_.Sync(GpuContext::Instance().Generation(), drop);
                const uint64_t id = next_id_++;
                decoders_.emplace(id, std::move(item));
                // Charged first, then handed to the ledger: the ledger may refuse to
                // keep it (pooling off) or evict it right away, and `Drop` returns the
                // bytes of whatever it let go, which keeps the account balanced.
                GpuContext::Instance().AddResidentBytes(bytes);
                ledger_.Put(key, bytes, id, drop);
                Drop(drop);
            }

            bool AcquireSurface(uint32_t device_slot, ID3D12Device* device,
                uint32_t width, uint32_t height, PooledSurface& out,
                std::string& error)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    std::vector<pool::Slot> drop;
                    pool::Slot taken;
                    ledger_.Sync(GpuContext::Instance().Generation(), drop);
                    if (ledger_.Take(SurfaceKey(device_slot, width, height),
                            &taken) != 0 &&
                        TakeObject(surfaces_, taken.id, out))
                    {
                        GpuContext::Instance().ReleaseResidentBytes(out.bytes);
                        GpuContext::Instance().NotePoolHit();
                        Drop(drop);
                        return true;
                    }
                    if (taken.id != 0)
                        GpuContext::Instance().ReleaseResidentBytes(taken.bytes);
                    Drop(drop);
                }
                GpuContext::Instance().NotePoolMiss();
                if (!CreateOutputSurface(device, width, height, out.resource, error))
                    return false;
                out.device = device_slot;
                out.width = width;
                out.height = height;
                out.bytes = Nv12Bytes(width, height);
                return true;
            }

            void ReleaseSurface(PooledSurface& item)
            {
                if (!item.resource)
                    return;
                const pool::Key key = SurfaceKey(item.device, item.width, item.height);
                const uint64_t bytes = item.bytes;
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<pool::Slot> drop;
                ledger_.Sync(GpuContext::Instance().Generation(), drop);
                const uint64_t id = next_id_++;
                surfaces_.emplace(id, std::move(item));
                GpuContext::Instance().AddResidentBytes(bytes);
                ledger_.Put(key, bytes, id, drop);
                Drop(drop);
            }

            bool AcquireBuffer(uint32_t device_slot, ID3D12Device* device,
                uint64_t bytes, D3D12_HEAP_TYPE heap, PooledBuffer& out,
                std::string& error)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    std::vector<pool::Slot> drop;
                    pool::Slot taken;
                    ledger_.Sync(GpuContext::Instance().Generation(), drop);
                    if (ledger_.Take(BufferKey(device_slot, bytes, heap), &taken) != 0 &&
                        TakeObject(buffers_, taken.id, out))
                    {
                        GpuContext::Instance().ReleaseResidentBytes(out.bytes);
                        GpuContext::Instance().NotePoolHit();
                        Drop(drop);
                        return true;
                    }
                    if (taken.id != 0)
                        GpuContext::Instance().ReleaseResidentBytes(taken.bytes);
                    Drop(drop);
                }
                GpuContext::Instance().NotePoolMiss();
                if (!CreateBuffer(device, bytes, heap, out.resource, error))
                    return false;
                out.device = device_slot;
                out.bytes = bytes;
                out.heap = heap;
                return true;
            }

            void ReleaseBuffer(PooledBuffer& item)
            {
                if (!item.resource)
                    return;
                const pool::Key key = BufferKey(item.device, item.bytes, item.heap);
                const uint64_t bytes = item.bytes;
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<pool::Slot> drop;
                ledger_.Sync(GpuContext::Instance().Generation(), drop);
                const uint64_t id = next_id_++;
                buffers_.emplace(id, std::move(item));
                GpuContext::Instance().AddResidentBytes(bytes);
                ledger_.Put(key, bytes, id, drop);
                Drop(drop);
            }

            // Hands back a closed pair whose allocator is idle (the caller only
            // returns one after the fence that guards it has been signalled).
            bool AcquireCommandPair(uint32_t device_slot, ID3D12Device* device,
                PooledCommandPair& out, std::string& error)
            {
                PooledCommandPair item;
                bool reused = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    std::vector<pool::Slot> drop;
                    pool::Slot taken;
                    ledger_.Sync(GpuContext::Instance().Generation(), drop);
                    if (ledger_.Take(CommandKey(device_slot), &taken) != 0 &&
                        TakeObject(commands_, taken.id, item))
                    {
                        GpuContext::Instance().ReleaseResidentBytes(item.bytes);
                        GpuContext::Instance().NotePoolHit();
                        reused = true;
                    }
                    else if (taken.id != 0)
                    {
                        GpuContext::Instance().ReleaseResidentBytes(taken.bytes);
                    }
                    Drop(drop);
                }
                if (!reused)
                    GpuContext::Instance().NotePoolMiss();
                if (!item.allocator || !item.list)
                {
                    HRESULT hr = device->CreateCommandAllocator(
                        D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE,
                        __uuidof(ID3D12CommandAllocator),
                        reinterpret_cast<void**>(item.allocator.Put()));
                    if (FAILED(hr))
                    {
                        error = "d3d12-video: CreateCommandAllocator failed " +
                            Hex(hr);
                        return false;
                    }
                    // Video command lists are created by the device, not by the
                    // video interface. The list comes back recording, so it is
                    // closed at once: an open list keeps its allocator busy and
                    // the next Reset would fail with E_FAIL.
                    hr = device->CreateCommandList(0,
                        D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE,
                        item.allocator.Get(), nullptr,
                        __uuidof(ID3D12VideoDecodeCommandList),
                        reinterpret_cast<void**>(item.list.Put()));
                    if (FAILED(hr))
                    {
                        error = "d3d12-video: video decode command list creation "
                            "failed " + Hex(hr);
                        return false;
                    }
                    hr = item.list->Close();
                    if (FAILED(hr))
                    {
                        error = "d3d12-video: closing the video decode list failed " +
                            Hex(hr);
                        return false;
                    }
                    item.bytes = kDecoderHeapSlack;
                }
                // Both a reused and a fresh pair leave here ready to record.
                HRESULT hr = item.allocator->Reset();
                if (FAILED(hr))
                {
                    error = "d3d12-video: video decode allocator reset failed " +
                        Hex(hr);
                    return false;
                }
                // A video decode list takes no pipeline state, unlike a graphics
                // list's two-argument Reset.
                hr = item.list->Reset(item.allocator.Get());
                if (FAILED(hr))
                {
                    error = "d3d12-video: video decode list reset failed " + Hex(hr);
                    return false;
                }
                item.device = device_slot;
                out = std::move(item);
                return true;
            }

            void ReleaseCommandPair(PooledCommandPair& item)
            {
                if (!item.allocator || !item.list)
                    return;
                if (item.bytes == 0)
                    item.bytes = kDecoderHeapSlack;
                const uint64_t bytes = item.bytes;
                const uint32_t device = item.device;
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<pool::Slot> drop;
                ledger_.Sync(GpuContext::Instance().Generation(), drop);
                const uint64_t id = next_id_++;
                commands_.emplace(id, std::move(item));
                GpuContext::Instance().AddResidentBytes(bytes);
                ledger_.Put(CommandKey(device), bytes, id, drop);
                Drop(drop);
            }

        private:
            ResidentPool()
                : ledger_(pool::Ledger::BudgetFromEnv(
                      std::getenv("IMAGELOADER_D3D12_POOL_MB")),
                      pool::Ledger::BudgetFromEnv(
                          std::getenv("IMAGELOADER_D3D12_STAGING_MB"),
                          pool::Ledger::kDefaultStagingBudgetBytes))
            {
                GpuContext::Instance().NotePoolBudget(ledger_.Budget(),
                    ledger_.StagingBudget());
            }

            // Moves the object behind an id out of its map. A ledger slot without an
            // object cannot happen (both are updated under the same lock), but a
            // missing one is treated as a miss rather than an assert.
            template <class T, class Map>
            static bool TakeObject(Map& objects, uint64_t id, T& out)
            {
                const auto it = objects.find(id);
                if (it == objects.end())
                    return false;
                out = std::move(it->second);
                objects.erase(it);
                return true;
            }

            // Destroys what the ledger let go and returns its bytes to the resident
            // account. Called under the lock, so the maps and the ledger cannot
            // disagree.
            void Drop(const std::vector<pool::Slot>& drop)
            {
                if (drop.empty())
                    return;
                for (const pool::Slot& slot : drop)
                {
                    switch (slot.key.kind)
                    {
                    case pool::Kind::Decoder: decoders_.erase(slot.id); break;
                    case pool::Kind::Surface: surfaces_.erase(slot.id); break;
                    case pool::Kind::Buffer: buffers_.erase(slot.id); break;
                    case pool::Kind::Command: commands_.erase(slot.id); break;
                    }
                    GpuContext::Instance().ReleaseResidentBytes(slot.bytes);
                }
            }

            std::mutex mutex_;
            pool::Ledger ledger_;
            uint64_t next_id_ = 1;
            std::map<uint64_t, PooledDecoderPair> decoders_;
            std::map<uint64_t, PooledSurface> surfaces_;
            std::map<uint64_t, PooledBuffer> buffers_;
            std::map<uint64_t, PooledCommandPair> commands_;
        };

        // Leases: every object a decode borrows goes back to the pool when the
        // lease dies, including on an early return. `pool` stays false when the
        // decode touched the object in a way that leaves its state unknown (a
        // surface that was transitioned into VIDEO_DECODE_WRITE and never copied
        // out), and then the object is simply dropped.
        struct DecoderLease
        {
            PooledDecoderPair pair;
            bool pool = false;
            ~DecoderLease()
            {
                if (pool)
                    ResidentPool::Instance().ReleaseDecoderPair(pair);
            }
        };

        struct SurfaceLease
        {
            PooledSurface surface;
            bool pool = false;
            ~SurfaceLease()
            {
                if (pool)
                    ResidentPool::Instance().ReleaseSurface(surface);
            }
            ID3D12Resource* Get() const { return surface.resource.Get(); }
        };

        struct BufferLease
        {
            PooledBuffer buffer;
            bool pool = false;
            ~BufferLease()
            {
                if (pool)
                    ResidentPool::Instance().ReleaseBuffer(buffer);
            }
            ID3D12Resource* Get() const { return buffer.resource.Get(); }
        };

        // An allocator/list pair whose list is recording when the lease is handed
        // out. It goes back to the pool only after the fence wait, so a failed or
        // abandoned decode drops it instead of handing a busy pair out.
        struct CommandLease
        {
            PooledCommandPair command;
            bool pool = false;
            ~CommandLease()
            {
                if (pool)
                    ResidentPool::Instance().ReleaseCommandPair(command);
            }
            ID3D12VideoDecodeCommandList* List() const
            {
                return command.list.Get();
            }
        };

        // Holds a read-back buffer that a transient tile is still reading. The
        // lease's destructor returns the buffer to the pool only after the frame
        // is unmapped, so the pool never hands out a mapped buffer.
        struct ReadbackFrame
        {
            BufferLease readback;
            void* mapped = nullptr;
            // Bytes this frame keeps on the in-flight account until it dies.
            uint64_t bytes = 0;

            ~ReadbackFrame()
            {
                if (mapped != nullptr && readback.Get() != nullptr)
                    readback.Get()->Unmap(0, nullptr);
                if (bytes != 0)
                    GpuContext::Instance().ReleaseBytes(bytes);
            }
        };

        // One picture, start to finish. The caller serialises on the session
        // mutex, so this can assume the queue is idle. `device_slot` names the card
        // this submission runs on: every object taken from the pool and every queue
        // it touches belongs to that card (N-17c).
        IvpStatus DecodePicture(uint32_t device_slot, ID3D12Device* device,
            ID3D12VideoDevice* video, Session& session, const GUID& profile,
            const Submission& submission, DecodedTile& out, std::string& error)
        {
            const uint32_t width = submission.coded_width;
            const uint32_t height = submission.coded_height;
            const StageTrace trace0;
            if (width == 0 || height == 0 || (width & 1u) != 0 ||
                (height & 1u) != 0)
            {
                error = "d3d12-video: NV12 output needs even coded dimensions";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (submission.picture == nullptr || submission.picture_size == 0 ||
                submission.slices == nullptr || submission.slice_bytes == 0 ||
                submission.bitstream == nullptr || submission.bitstream_size == 0)
            {
                error = "d3d12-video: the submission is missing its parameters, "
                    "slice table or bitstream";
                return IVP_STATUS_UNSUPPORTED;
            }

            D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT support{};
            support.NodeIndex = 0;
            support.Configuration.DecodeProfile = profile;
            support.Configuration.BitstreamEncryption =
                D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
            support.Configuration.InterlaceType =
                D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
            support.Width = width;
            support.Height = height;
            support.DecodeFormat = DXGI_FORMAT_NV12;
            support.FrameRate.Numerator = 30;
            support.FrameRate.Denominator = 1;
            support.BitRate = 0;
            HRESULT hr = video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &support, sizeof(support));
            if (FAILED(hr) ||
                (support.SupportFlags & D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED)
                    == 0)
            {
                error = "d3d12-video: the driver refuses " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    " NV12 decode for this profile";
                return IVP_STATUS_UNSUPPORTED;
            }
            StageTraceSay("support-query", trace0.Lap());

            SurfaceLease output;
            if (!ResidentPool::Instance().AcquireSurface(device_slot, device, width,
                    height, output.surface, error))
                return IVP_STATUS_UNSUPPORTED;

            // The decoder and its heap are the most expensive pair to create and
            // carry nothing picture-specific, so they come from the pool too.
            DecoderLease decoder;
            if (!ResidentPool::Instance().AcquireDecoderPair(device_slot, video,
                    profile, width, height, decoder.pair, error))
            {
                if (IsDeviceLost(device))
                    GpuContext::Instance().MarkLost();
                return IVP_STATUS_UNSUPPORTED;
            }

            // Compressed bytes go through a buffer the driver can read; the slice
            // table refers to offsets inside it.
            BufferLease bitstream_buffer;
            if (!ResidentPool::Instance().AcquireBuffer(device_slot, device,
                    submission.bitstream_size, D3D12_HEAP_TYPE_UPLOAD,
                    bitstream_buffer.buffer, error))
                return IVP_STATUS_UNSUPPORTED;
            {
                void* mapped = nullptr;
                hr = bitstream_buffer.Get()->Map(0, nullptr, &mapped);
                if (FAILED(hr))
                {
                    error = "d3d12-video: mapping the bitstream failed " + Hex(hr);
                    return IVP_STATUS_UNSUPPORTED;
                }
                std::memcpy(mapped, submission.bitstream,
                    submission.bitstream_size);
                bitstream_buffer.Get()->Unmap(0, nullptr);
            }

            // The read-back target follows the surface's copyable layout. NV12
            // is multiplanar, so the device reports one footprint per plane and
            // the copy has to be issued once per plane: with a single footprint
            // only the luma plane is transferred (FFmpeg's d3d12va read-back
            // walks the planes the same way).
            const D3D12_RESOURCE_DESC output_desc = output.Get()->GetDesc();
            D3D12_FEATURE_DATA_FORMAT_INFO format_info{};
            format_info.Format = output_desc.Format;
            hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,
                &format_info, sizeof(format_info));
            if (FAILED(hr) || format_info.PlaneCount != kPlaneCount)
            {
                error = "d3d12-video: the output surface is not a two-plane "
                    "format";
                return IVP_STATUS_UNSUPPORTED;
            }
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[kPlaneCount]{};
            UINT64 total_bytes = 0;
            device->GetCopyableFootprints(&output_desc, 0, kPlaneCount, 0,
                layouts, nullptr, nullptr, &total_bytes);
            // The GPU path reads the surface as a shader resource and writes RGBA,
            // so it needs four bytes per pixel in the read-back where the CPU path
            // needs 1.5. Taking the larger buffer either way keeps the fallback
            // inside the same lease (the pool matches "at least this size").
            std::string convert_error;
            if (GpuConvertEnabled() &&
                !EnsureGpuConvert(device, session.gpu_convert, convert_error))
            {
                GpuContext::Instance().NoteWarning(convert_error +
                    "; every decode falls back to the CPU conversion");
            }
            const bool gpu_convert = session.gpu_convert.ready;
            const uint64_t rgba_bytes =
                static_cast<uint64_t>(width) * height * 4;
            // The read-back can outlive this call: a transient tile borrows the
            // mapped rows instead of copying them, so the lease rides along in a
            // shared holder that unmaps and returns the buffer when the tile dies
            // (design §7.2.6).
            auto readback_frame = std::make_shared<ReadbackFrame>();
            BufferLease& readback = readback_frame->readback;
            if (!ResidentPool::Instance().AcquireBuffer(device_slot, device,
                    gpu_convert ? rgba_bytes : total_bytes,
                    D3D12_HEAP_TYPE_READBACK, readback.buffer, error))
                return IVP_STATUS_UNSUPPORTED;

            const uint64_t gpu_bytes = readback.buffer.bytes +
                static_cast<uint64_t>(width) * height * 3 / 2 +
                submission.bitstream_size + (gpu_convert ? rgba_bytes : 0);
            GpuContext::Instance().AddBytes(gpu_bytes);

            // The allocator/list pair is the most expensive thing a block rebuilt:
            // 8~9 ms at 4K, more than the decode itself (§7.2.4). It comes from
            // the pool recording, so nothing is created here on a hit. Video
            // command lists must be made by the device (not the video interface)
            // with the decode list type; the pool does that on a miss.
            CommandLease command;
            if (!ResidentPool::Instance().AcquireCommandPair(device_slot, device,
                    command.command, error))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                return IVP_STATUS_UNSUPPORTED;
            }
            ID3D12VideoDecodeCommandList* list = command.List();
            StageTraceSay("pool+record", trace0.Lap());

            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition.pResource = output.Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter =
                D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE;
            list->ResourceBarrier(1, &barrier);

            // The two arguments every codec here needs: the picture parameters
            // (conformance window, tiling, quantiser state) and the slice or tile
            // table that splits the bitstream. FFmpeg's d3d12va path submits the
            // same pair, in this order, per D3D12_VIDEO_DECODE_MAX_ARGUMENTS.
            D3D12_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS input{};
            input.NumFrameArguments = 2;
            input.FrameArguments[0].Type =
                D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS;
            input.FrameArguments[0].Size =
                static_cast<UINT>(submission.picture_size);
            input.FrameArguments[0].pData =
                const_cast<void*>(submission.picture);
            input.FrameArguments[1].Type =
                D3D12_VIDEO_DECODE_ARGUMENT_TYPE_SLICE_CONTROL;
            input.FrameArguments[1].Size =
                static_cast<UINT>(submission.slice_bytes);
            input.FrameArguments[1].pData = const_cast<void*>(submission.slices);
            input.pHeap = decoder.pair.heap.Get();
            input.CompressedBitstream.pBuffer = bitstream_buffer.Get();
            input.CompressedBitstream.Offset = 0;
            input.CompressedBitstream.Size =
                static_cast<UINT>(submission.bitstream_size);
            // A still has no reference pictures; every list is empty.
            input.ReferenceFrames.NumTexture2Ds = 0;
            input.ReferenceFrames.ppTexture2Ds = nullptr;
            input.ReferenceFrames.pSubresources = nullptr;
            input.ReferenceFrames.ppHeaps = nullptr;

            D3D12_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS output_args{};
            output_args.pOutputTexture2D = output.Get();
            output_args.OutputSubresource = 0;
            // No hardware format conversion: the read-back is NV12 and the CPU
            // matrix produces RGBA, exactly like the software paths.
            output_args.ConversionArguments.Enable = 0;

            list->DecodeFrame(decoder.pair.decoder.Get(), &output_args, &input);

            // Back to COMMON: the read-back is a separate COPY list, and it needs a
            // known state to transition from.
            barrier.Transition.StateBefore =
                D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &barrier);

            hr = list->Close();
            if (FAILED(hr))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                // The close is where a profile that only looks right fails: the
                // driver answers every support query for a GUID it enumerated and
                // then rejects the recorded list because the picture parameters do
                // not belong to that decoder (measured on all nine profiles a GTX
                // 960M enumerates, E_INVALIDARG; design §7.2.2). Naming the
                // submission keeps that distinguishable from a real device error.
                error = "d3d12-video: command list close failed " + Hex(hr) +
                    " (profile " + submission.label + ")";
                return IVP_STATUS_UNSUPPORTED;
            }
            ID3D12CommandList* lists[] = {list};
            session.decode_queue->ExecuteCommandLists(1, lists);
            if (!WaitForQueue(session, error))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                if (IsDeviceLost(device))
                {
                    GpuContext::Instance().MarkLost();
                    ResetSession(session);
                }
                return IVP_STATUS_UNSUPPORTED;
            }
            if (IsDeviceLost(device))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                GpuContext::Instance().MarkLost();
                ResetSession(session);
                error = "d3d12-video: the device was removed during the decode";
                return IVP_STATUS_UNSUPPORTED;
            }
            StageTraceSay("decode+wait", trace0.Lap());

            // The decode queue is idle, so the conversion (or, when the shader
            // path is unavailable, the copy) can start without a cross-queue
            // dependency.
            bool converted_on_gpu = false;
            if (gpu_convert)
            {
                std::string gpu_error;
                if (ConvertOnGpu(device, session, output.Get(), readback.Get(),
                        width, height, gpu_error))
                {
                    converted_on_gpu = true;
                }
                else
                {
                    // The surface may be left mid-transition, so a fallback needs
                    // a device that is still there; anything else drops the block
                    // instead of reading a half-converted frame.
                    GpuContext::Instance().NoteWarning(gpu_error +
                        "; this block falls back to the CPU conversion");
                    if (IsDeviceLost(device))
                    {
                        GpuContext::Instance().ReleaseBytes(gpu_bytes);
                        GpuContext::Instance().MarkLost();
                        ResetSession(session);
                        return IVP_STATUS_UNSUPPORTED;
                    }
                }
            }
            if (!converted_on_gpu &&
                !CopyToReadback(device, session, output.Get(), readback.Get(),
                    layouts, error))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                if (IsDeviceLost(device))
                {
                    GpuContext::Instance().MarkLost();
                    ResetSession(session);
                }
                return IVP_STATUS_UNSUPPORTED;
            }
            StageTraceSay("convert+readback", trace0.Lap());

            void* mapped = nullptr;
            hr = readback.Get()->Map(0, nullptr, &mapped);
            if (FAILED(hr))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                error = "d3d12-video: mapping the read-back failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }
            StageTraceSay("map", trace0.Lap());

            const uint8_t* base = static_cast<const uint8_t*>(mapped);
            if (converted_on_gpu)
            {
                if (IsZeroSurfaceRgba(base, rgba_bytes))
                {
                    GpuContext::Instance().NoteWarning(
                        std::string("d3d12-video: ") + submission.label +
                        " decode wrote an all-zero surface (" +
                        std::to_string(width) + "x" + std::to_string(height) +
                        "); the driver accepted the submission but produced no "
                        "picture (design §7.2.2)");
                }
                const uint32_t display_width = submission.display_width != 0
                    ? submission.display_width
                    : width;
                const uint32_t display_height = submission.display_height != 0
                    ? submission.display_height
                    : height;
                const bool borrow = CanBorrowReadback(out.transient, width, height,
                    submission.display_width, submission.display_height);
                out.width = width;
                out.height = height;
                out.stride = width * 4;
                out.format = IVP_FORMAT_RGBA8;
                out.source_bytes = 0;
                if (borrow)
                {
                    // The tile is read once by its caller, so hand over the
                    // mapped rows instead of copying 33 MB into owned pixels
                    // (design §7.2.6). The read-back stays out of the pool and
                    // mapped for as long as the tile lives; everything else is
                    // already finished with and goes back now.
                    out.pixels.clear();
                    out.borrowed = base;
                    readback_frame->mapped = mapped;
                    readback_frame->bytes = readback.buffer.bytes;
                    out.keep_alive = readback_frame;
                    StageTraceSay("borrow", trace0.Lap());
                    GpuContext::Instance().ReleaseBytes(
                        gpu_bytes - readback.buffer.bytes);
                    output.pool = true;
                    readback.pool = true;
                    bitstream_buffer.pool = true;
                    decoder.pool = true;
                    command.pool = true;
                    GpuContext::Instance().NoteDecode();
                    return IVP_STATUS_OK;
                }
                out.pixels.assign(base, base + rgba_bytes);
                readback.Get()->Unmap(0, nullptr);
                StageTraceSay("assign", trace0.Lap());
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                output.pool = true;
                readback.pool = true;
                bitstream_buffer.pool = true;
                decoder.pool = true;
                command.pool = true;
                if (!CropToDisplay(display_width, display_height, out, error))
                    return IVP_STATUS_UNSUPPORTED;
                StageTraceSay("crop", trace0.Lap());
                GpuContext::Instance().NoteDecode();
                return IVP_STATUS_OK;
            }
            // Each plane sits at its own offset in the staging buffer and may use
            // its own row pitch, so the two strides are taken separately.
            const uint32_t stride = layouts[0].Footprint.RowPitch;
            const uint32_t chroma_stride = layouts[1].Footprint.RowPitch;
            const uint8_t* plane_y = base + layouts[0].Offset;
            const uint8_t* plane_uv = base + layouts[1].Offset;

            // A driver that reports success and writes nothing leaves the surface
            // cleared. The block is still served (the pixels are just wrong), so
            // this is a warning on GpuContext rather than a failure or a counted
            // fallback (§7.2.2).
            if (IsBlackLumaPlane(plane_y, stride, width, height))
            {
                GpuContext::Instance().NoteWarning(
                    std::string("d3d12-video: ") + submission.label +
                    " decode wrote an all-zero surface (" +
                    std::to_string(width) + "x" + std::to_string(height) +
                    "); the driver accepted the submission but produced no "
                    "picture (design §7.2.2)");
            }

            ConvertNv12ToRgba(plane_y, stride, plane_uv, chroma_stride, width,
                height, out.pixels);
            readback.Get()->Unmap(0, nullptr);

            out.width = width;
            out.height = height;
            out.stride = width * 4;
            out.format = IVP_FORMAT_RGBA8;
            out.source_bytes = 0;

            GpuContext::Instance().ReleaseBytes(gpu_bytes);

            // Everything borrowed is in a state the next decode can start from:
            // the copy list left the surface in COMMON, the read-back was unmapped,
            // the upload buffer was unmapped, the decode list was closed and its
            // fence has been passed, and the decoder/heap pair finished a complete
            // frame. Only now do the leases hand them back, so an abort earlier on
            // still drops its objects instead of poisoning the pool.
            output.pool = true;
            readback.pool = true;
            bitstream_buffer.pool = true;
            decoder.pool = true;
            command.pool = true;

            // The codec's own padding (HEVC conformance window, AV1 render size)
            // is not image content: crop it here instead of pushing it to the
            // sampler.
            const uint32_t display_width = submission.display_width != 0
                ? submission.display_width
                : width;
            const uint32_t display_height = submission.display_height != 0
                ? submission.display_height
                : height;
            if (!CropToDisplay(display_width, display_height, out, error))
                return IVP_STATUS_UNSUPPORTED;
            // Counted only now: a crop that fails did not serve the block, and a
            // counter that moved for a refusal would be another fake success.
            GpuContext::Instance().NoteDecode();
            return IVP_STATUS_OK;
        }

        // HEVC hands the driver slice NAL units separated by 3-byte start codes
        // (the layout FFmpeg's d3d12va_hevc builds) plus a slice table whose
        // offsets are relative to that buffer. The parser produces 4-byte start
        // codes and offsets into its own buffer, so the bytes are re-packed here
        // rather than handed over as-is.
        bool PrepareHevc(const HevcDecodeUnit& unit, std::vector<uint8_t>& buffer,
            std::vector<DXVA_Slice_HEVC_Short>& slices, std::string& error)
        {
            if (unit.params.scaling_list_enabled_flag != 0)
            {
                // Scaling lists need DXVA_Qmatrix_HEVC, which this backend does
                // not carry; feeding the driver a picture without them would be
                // silently wrong.
                error = "d3d12-video: HEVC scaling lists are not supported";
                return false;
            }
            // NV12 is 8-bit 4:2:0, and the driver does not fail on a stream that
            // needs more: it decodes 10/12-bit or 4:2:2/4:4:4 into the same
            // surface and hands back garbage (measured `mean |delta|` 66~88
            // against libde265, i.e. no visible error, just a wrong picture).
            // Rejecting here is what makes `BackendSet` fall back to the CPU
            // backends (§7.1) instead of presenting that garbage as success.
            if (unit.params.bit_depth_luma_minus8 != 0 ||
                unit.params.bit_depth_chroma_minus8 != 0 ||
                unit.params.chroma_format_idc != 1u)
            {
                error = "d3d12-video: only 8-bit 4:2:0 (NV12) is supported; "
                        "this stream needs the CPU backends";
                return false;
            }
            buffer.clear();
            slices.clear();
            slices.reserve(unit.slices.size());
            for (const DXVA_Slice_HEVC_Short& source : unit.slices)
            {
                const uint32_t offset = source.BSNALunitDataLocation;
                const uint32_t size = source.SliceBytesInBuffer;
                // The parser's entries start at a 4-byte start code and count it
                // in the size; D3D12 wants a 3-byte one and counts that instead.
                if (size < 4 || static_cast<size_t>(offset) + size >
                        unit.bitstream.size())
                {
                    error = "d3d12-video: HEVC slice table points outside the "
                        "bitstream";
                    return false;
                }
                const uint32_t position = static_cast<uint32_t>(buffer.size());
                buffer.push_back(0);
                buffer.push_back(0);
                buffer.push_back(1);
                buffer.insert(buffer.end(), unit.bitstream.begin() + offset + 4,
                    unit.bitstream.begin() + offset + size);
                DXVA_Slice_HEVC_Short slice{};
                slice.BSNALunitDataLocation = position;
                slice.SliceBytesInBuffer =
                    static_cast<UINT>(buffer.size() - position);
                slice.wBadSliceChopping = 0;
                slices.push_back(slice);
            }
            return true;
        }

        class D3d12Backend : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "d3d12-video"; }

            uint32_t Kind() const override { return IVP_LOAD_BACKEND_HARDWARE; }

            bool Available() const override
            {
                return GpuContext::Instance().Available();
            }

            // A codec is claimed only when this build's switch is on *and* the
            // driver exposes its profile: the switch alone would advertise a
            // codec the machine cannot decode.
            // A codec is claimed only when this build's switch is on, the driver
            // exposes its profile, and the driver has not already refused it three
            // times: after that the claim is withdrawn and the source goes straight
            // to the software decoder (§7.1, the CPU path is the answer, not a
            // retry). Withdrawing it here also drops INFO's HARDWARE_DECODE bit for
            // a codec nothing can decode.
            bool SupportsPixels(uint32_t codec) const override
            {
                if (!Claimed(codec))
                    return false;
                GpuContext& gpu = GpuContext::Instance();
                return gpu.Available() && gpu.HasProfile(codec) &&
                    !gpu.Disabled(codec);
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                const StageTrace trace_in;
                StageTraceSay("body-in", trace_in.Lap());
                if (request.codec != IVP_LOAD_CODEC_HEVC &&
                    request.codec != IVP_LOAD_CODEC_AV1)
                {
                    error = "d3d12-video: codec " +
                        std::to_string(request.codec) + " is not a pixel codec "
                        "here";
                    return IVP_STATUS_UNSUPPORTED;
                }
                if (!Claimed(request.codec))
                {
                    error = "d3d12-video: codec " +
                        std::to_string(request.codec) +
                        " is compiled out (neither IMAGELOADER_D3D12_DECODE_HEVC "
                        "nor IMAGELOADER_D3D12_DECODE_AV1 claims it)";
                    return IVP_STATUS_UNSUPPORTED;
                }
                if (request.data == nullptr || request.size == 0)
                {
                    error = "d3d12-video: the request carries no bytes";
                    return IVP_STATUS_UNSUPPORTED;
                }

                GpuDeviceHandles handles;
                const StageTrace trace_backend;
                GpuContext& gpu = GpuContext::Instance();
                // A profile can exist while this block is too large for the
                // driver's decoder surfaces. Asking before the submission saves a
                // full bind+parse+query per tile and answers with the same words
                // the CPU fallback would; the answer is memoised per codec, so the
                // burst of same-geometry tiles pays one driver call, not one each.
                if (request.width != 0 && request.height != 0)
                {
                    uint32_t tier = 0;
                    std::string support_error;
                    if (!gpu.DecodeSupport(request.codec, request.width,
                            request.height, tier, support_error))
                    {
                        error = support_error;
                        return IVP_STATUS_UNSUPPORTED;
                    }
                }
                if (!gpu.BindDevices(request.codec, handles))
                {
                    error = "d3d12-video: " + gpu.LastError();
                    return IVP_STATUS_UNSUPPORTED;
                }
                StageTraceSay("bind", trace_backend.Lap());

                Submission submission;
                submission.codec = request.codec;
                // The profile is resolved *after* the stream has described itself
                // below (§7.2.2): what the driver is asked for is then a property of
                // this bitstream — codec, bit depth, chroma — and not a constant
                // compiled into the backend. The defaults are what this build can
                // read back today, and they are also what the AV1 path is left with
                // because Av1DxvaSupported already limits it to Profile0/8-bit/4:2:0.
                profile::Request shape;
                shape.codec = request.codec;
                std::vector<uint8_t> hevc_buffer;
                std::vector<DXVA_Slice_HEVC_Short> hevc_slices;
                DXVA_PicParams_AV1 av1_params{};
                std::vector<DXVA_Tile_AV1> av1_tiles;

                if (request.codec == IVP_LOAD_CODEC_HEVC)
                {
                    HevcDecodeUnit unit;
                    std::string parse_error;
                    if (!ParseHevcAccessUnit(request.data, request.size, unit,
                            parse_error))
                    {
                        error = parse_error;
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    // What the stream says, before anything gates it: the catalog
                    // then picks Main or Main10 for this picture instead of the
                    // backend naming one of them up front.
                    shape.bit_depth = 8 + unit.params.bit_depth_luma_minus8;
                    shape.chroma = static_cast<profile::Chroma>(
                        unit.params.chroma_format_idc);
                    if (!PrepareHevc(unit, hevc_buffer, hevc_slices, error))
                        return IVP_STATUS_UNSUPPORTED;
                    submission.picture = &unit.params;
                    submission.picture_size = sizeof(unit.params);
                    submission.slices = hevc_slices.data();
                    submission.slice_bytes =
                        sizeof(DXVA_Slice_HEVC_Short) * hevc_slices.size();
                    submission.bitstream = hevc_buffer.data();
                    submission.bitstream_size = hevc_buffer.size();
                    submission.coded_width = unit.coded_width;
                    submission.coded_height = unit.coded_height;
                    submission.display_width = unit.display_width;
                    submission.display_height = unit.display_height;
                }
                else
                {
                    Av1Picture picture;
                    std::string parse_error;
                    if (!ParseAv1AccessUnit(request.data, request.size, picture,
                            parse_error))
                    {
                        error = parse_error;
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    if (!Av1DxvaSupported(picture, error))
                        return IVP_STATUS_UNSUPPORTED;
                    // One output surface, so the current picture occupies index 0.
                    FillAv1PicParams(picture, 0, av1_params);
                    FillAv1Tiles(picture, av1_tiles);
                    if (av1_tiles.empty())
                    {
                        error = "d3d12-video: the AV1 tile group is empty";
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    submission.picture = &av1_params;
                    submission.picture_size = sizeof(av1_params);
                    submission.slices = av1_tiles.data();
                    submission.slice_bytes =
                        sizeof(DXVA_Tile_AV1) * av1_tiles.size();
                    submission.bitstream = picture.tile_data.data();
                    submission.bitstream_size = picture.tile_data.size();
                    submission.coded_width = picture.frame.width;
                    submission.coded_height = picture.frame.height;
                    submission.display_width = picture.frame.have_render_size
                        ? picture.frame.render_width
                        : picture.frame.width;
                    submission.display_height = picture.frame.have_render_size
                        ? picture.frame.render_height
                        : picture.frame.height;
                }

                if (request.width != 0 && request.height != 0 &&
                    (request.width != submission.display_width ||
                        request.height != submission.display_height))
                {
                    error = "d3d12-video: the declared geometry " +
                        std::to_string(request.width) + "x" +
                        std::to_string(request.height) +
                        " differs from the picture " +
                        std::to_string(submission.display_width) + "x" +
                        std::to_string(submission.display_height);
                    return IVP_STATUS_UNSUPPORTED;
                }

                // Now that the stream has described itself, ask which of the
                // profiles this driver enumerated should carry it. A refusal here is
                // the catalog's answer (no-profile-on-this-driver /
                // profile-not-supported-for-this-stream) and goes back to the caller
                // as UNSUPPORTED, so BackendSet hands the block to libde265/dav1d.
                profile::Entry entry{};
                std::string profile_error;
                if (!gpu.ResolveProfile(shape, entry, profile_error))
                {
                    error = profile_error;
                    return IVP_STATUS_UNSUPPORTED;
                }
                const GUID profile = ProfileGuid(entry.id);
                submission.label = entry.name;
                StageTraceSay("profile", trace_backend.Lap());

                Session& session = GetSession(handles.slot);
                std::lock_guard<std::mutex> lock(session.mutex);
                StageTraceSay("parse+lock", trace_backend.Lap());
                if (!EnsureSession(session, handles.device, error))
                    return IVP_STATUS_UNSUPPORTED;
                const IvpStatus status = DecodePicture(handles.slot, handles.device,
                    handles.video, session, profile, submission, out, error);
                StageTraceSay("backend-total", trace_backend.Lap());
                if (status == IVP_STATUS_OK)
                {
                    gpu.NoteDecodeSuccess(request.codec);
                }
                else
                {
                    // The block is retried on the software decoder by the backend
                    // set, so this is not a failure the caller sees. Three such
                    // refusals in a row mean the driver will not serve this codec
                    // at all: the claim is withdrawn and later blocks skip the
                    // hardware path entirely.
                    gpu.NoteDecodeFailure(request.codec, error);
                }
                return status;
            }
        };
    } // namespace

    D3d12ProbeResult ProbeD3d12(uint32_t width, uint32_t height)
    {
        D3d12ProbeResult result;
        GpuContext& gpu = GpuContext::Instance();
        if (!gpu.Available())
        {
            result.error = gpu.LastError();
            return result;
        }
        const GpuAdapterInfo& adapter = gpu.Adapter();
        result.device_available = true;
        result.adapter_name = adapter.name;
        result.vendor_id = adapter.vendor_id;
        result.device_id = adapter.device_id;
        result.profile_count = gpu.HasProfile(IVP_LOAD_CODEC_HEVC) ? 1u : 0u;
        if (gpu.HasProfile(IVP_LOAD_CODEC_AV1))
            ++result.profile_count;
        result.error = gpu.LastError();
        result.hevc_main_profile = gpu.HasProfile(IVP_LOAD_CODEC_HEVC);
        result.av1_profile0 = gpu.HasProfile(IVP_LOAD_CODEC_AV1);
        // What the driver enumerates, one line each, including profiles this build
        // has no row for: the report is the only place an unfamiliar GUID is visible.
        result.profile_report = gpu.ProfileReport();
        result.adapter_assignment = gpu.Assignment();

        std::string query_error;
        if (result.hevc_main_profile)
        {
            uint32_t tier = 0;
            result.hevc_decode_supported = gpu.DecodeSupport(
                IVP_LOAD_CODEC_HEVC, width, height, tier, query_error);
            if (result.hevc_decode_supported)
                result.hevc_decode_tier = tier;
        }
        if (result.av1_profile0)
        {
            uint32_t tier = 0;
            std::string av1_error;
            result.av1_decode_supported = gpu.DecodeSupport(
                IVP_LOAD_CODEC_AV1, width, height, tier, av1_error);
            if (result.av1_decode_supported)
                result.av1_decode_tier = tier;
        }
        return result;
    }

    std::shared_ptr<IDecodeBackend> CreateD3d12Backend()
    {
        // The resident pool is process-wide and reads its two budgets (P1-4b) out of
        // the environment once, on construction. Touching it here rather than on the
        // first decode means a machine that never claims a codec still has its
        // budgets resolved and reported (`imageloader_decode_test` prints them), so a
        // typo in IMAGELOADER_D3D12_POOL_MB / _STAGING_MB shows up in the log instead
        // of silently falling back on the one machine that finally decodes.
        ResidentPool::Instance();
        return std::make_shared<D3d12Backend>();
    }
} // namespace imageloader













