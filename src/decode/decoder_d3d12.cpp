#include "decoder_d3d12.h"

#include <windows.h>

#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "av1_dxva.h"
#include "av1_parser.h"
#include "gpu_context.h"
#include "hevc_parser.h"
#include "imageloader/loader_contract.h"
#include "nv12_convert.h"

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
        // Both are process-wide because the workloads are single stills and a
        // queue per block would cost more than the decode itself.
        struct Session
        {
            std::mutex mutex;
            Com<ID3D12CommandQueue> decode_queue;
            Com<ID3D12Fence> decode_fence;
            uint64_t decode_value = 0;
            Com<ID3D12CommandQueue> copy_queue;
            Com<ID3D12Fence> copy_fence;
            uint64_t copy_value = 0;
        };

        Session& GetSession()
        {
            static Session session;
            return session;
        }

        void ResetSession(Session& session)
        {
            session.decode_queue.Reset();
            session.decode_fence.Reset();
            session.decode_value = 0;
            session.copy_queue.Reset();
            session.copy_fence.Reset();
            session.copy_value = 0;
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
                session.copy_queue && session.copy_fence)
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
            session.decode_value = 0;
            session.copy_value = 0;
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

        // One picture, start to finish. The caller serialises on the session
        // mutex, so this can assume the queue is idle.
        IvpStatus DecodePicture(ID3D12Device* device, ID3D12VideoDevice* video,
            Session& session, const GUID& profile, const Submission& submission,
            DecodedTile& out, std::string& error)
        {
            const uint32_t width = submission.coded_width;
            const uint32_t height = submission.coded_height;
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

            Com<ID3D12Resource> output;
            if (!CreateOutputSurface(device, width, height, output, error))
                return IVP_STATUS_UNSUPPORTED;

            // The decoder descriptor carries only the profile (plus encryption and
            // interlace); geometry lives on the decoder heap.
            D3D12_VIDEO_DECODER_DESC decoder_desc{};
            decoder_desc.NodeMask = 0;
            decoder_desc.Configuration.DecodeProfile = profile;
            decoder_desc.Configuration.BitstreamEncryption =
                D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
            decoder_desc.Configuration.InterlaceType =
                D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
            Com<ID3D12VideoDecoder> decoder;
            hr = video->CreateVideoDecoder(&decoder_desc,
                __uuidof(ID3D12VideoDecoder),
                reinterpret_cast<void**>(decoder.Put()));
            if (FAILED(hr))
            {
                if (IsDeviceLost(device))
                    GpuContext::Instance().MarkLost();
                error = "d3d12-video: CreateVideoDecoder failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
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
            Com<ID3D12VideoDecoderHeap> heap;
            hr = video->CreateVideoDecoderHeap(&heap_desc,
                __uuidof(ID3D12VideoDecoderHeap),
                reinterpret_cast<void**>(heap.Put()));
            if (FAILED(hr))
            {
                error = "d3d12-video: CreateVideoDecoderHeap failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }

            // Compressed bytes go through a buffer the driver can read; the slice
            // table refers to offsets inside it.
            Com<ID3D12Resource> bitstream_buffer;
            if (!CreateBuffer(device, submission.bitstream_size,
                    D3D12_HEAP_TYPE_UPLOAD, bitstream_buffer, error))
                return IVP_STATUS_UNSUPPORTED;
            {
                void* mapped = nullptr;
                hr = bitstream_buffer->Map(0, nullptr, &mapped);
                if (FAILED(hr))
                {
                    error = "d3d12-video: mapping the bitstream failed " + Hex(hr);
                    return IVP_STATUS_UNSUPPORTED;
                }
                std::memcpy(mapped, submission.bitstream,
                    submission.bitstream_size);
                bitstream_buffer->Unmap(0, nullptr);
            }

            // The read-back target follows the surface's copyable layout. NV12
            // is multiplanar, so the device reports one footprint per plane and
            // the copy has to be issued once per plane: with a single footprint
            // only the luma plane is transferred (FFmpeg's d3d12va read-back
            // walks the planes the same way).
            const D3D12_RESOURCE_DESC output_desc = output->GetDesc();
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
            Com<ID3D12Resource> readback;
            if (!CreateBuffer(device, total_bytes, D3D12_HEAP_TYPE_READBACK,
                    readback, error))
                return IVP_STATUS_UNSUPPORTED;

            const uint64_t gpu_bytes = total_bytes +
                static_cast<uint64_t>(width) * height * 3 / 2 +
                submission.bitstream_size;
            GpuContext::Instance().AddBytes(gpu_bytes);

            Com<ID3D12CommandAllocator> allocator;
            hr = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE,
                __uuidof(ID3D12CommandAllocator),
                reinterpret_cast<void**>(allocator.Put()));
            if (FAILED(hr))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                error = "d3d12-video: CreateCommandAllocator failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }
            // Video command lists are created by the device, not by the video
            // interface: ID3D12Device::CreateCommandList takes the decode list type
            // and hands back ID3D12VideoDecodeCommandList through the IID.
            Com<ID3D12VideoDecodeCommandList> list;
            hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE,
                allocator.Get(), nullptr, __uuidof(ID3D12VideoDecodeCommandList),
                reinterpret_cast<void**>(list.Put()));
            if (FAILED(hr))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                error = "d3d12-video: video decode command list creation failed " +
                    Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }

            // CreateCommandList leaves the new list open for recording, so it must
            // not be reset here (a reset on an open list fails with E_FAIL). A
            // fresh allocator and list per decode make the reset unnecessary.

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
            input.pHeap = heap.Get();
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

            list->DecodeFrame(decoder.Get(), &output_args, &input);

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
                error = "d3d12-video: command list close failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }
            ID3D12CommandList* lists[] = {list.Get()};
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

            // The decode queue is idle, so the copy can start without a
            // cross-queue dependency.
            if (!CopyToReadback(device, session, output.Get(), readback.Get(),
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

            void* mapped = nullptr;
            hr = readback->Map(0, nullptr, &mapped);
            if (FAILED(hr))
            {
                GpuContext::Instance().ReleaseBytes(gpu_bytes);
                error = "d3d12-video: mapping the read-back failed " + Hex(hr);
                return IVP_STATUS_UNSUPPORTED;
            }

            const uint8_t* base = static_cast<const uint8_t*>(mapped);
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
            readback->Unmap(0, nullptr);

            out.width = width;
            out.height = height;
            out.stride = width * 4;
            out.format = IVP_FORMAT_RGBA8;
            out.source_bytes = 0;

            GpuContext::Instance().ReleaseBytes(gpu_bytes);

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
            bool SupportsPixels(uint32_t codec) const override
            {
                if (!Claimed(codec))
                    return false;
                GpuContext& gpu = GpuContext::Instance();
                return gpu.Available() && gpu.HasProfile(codec);
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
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
                GpuContext& gpu = GpuContext::Instance();
                if (!gpu.BindDevices(handles))
                {
                    error = "d3d12-video: " + gpu.LastError();
                    return IVP_STATUS_UNSUPPORTED;
                }
                GUID profile{};
                if (!gpu.DecoderProfile(request.codec, profile))
                {
                    error = "d3d12-video: the driver exposes no decoder profile "
                        "for codec " + std::to_string(request.codec);
                    return IVP_STATUS_UNSUPPORTED;
                }

                Submission submission;
                submission.codec = request.codec;
                std::vector<uint8_t> hevc_buffer;
                std::vector<DXVA_Slice_HEVC_Short> hevc_slices;
                DXVA_PicParams_AV1 av1_params{};
                std::vector<DXVA_Tile_AV1> av1_tiles;

                if (request.codec == IVP_LOAD_CODEC_HEVC)
                {
                    submission.label = "hevc";
                    HevcDecodeUnit unit;
                    std::string parse_error;
                    if (!ParseHevcAccessUnit(request.data, request.size, unit,
                            parse_error))
                    {
                        error = parse_error;
                        return IVP_STATUS_UNSUPPORTED;
                    }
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
                    submission.label = "av1-profile0";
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

                Session& session = GetSession();
                std::lock_guard<std::mutex> lock(session.mutex);
                if (!EnsureSession(session, handles.device, error))
                    return IVP_STATUS_UNSUPPORTED;
                return DecodePicture(handles.device, handles.video, session,
                    profile, submission, out, error);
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
        return std::make_shared<D3d12Backend>();
    }
} // namespace imageloader
