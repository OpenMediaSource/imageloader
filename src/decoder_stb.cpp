#include "decoder_backend.h"

#include <climits>
#include <cstring>
#include <mutex>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4244 4456 4457 4459 4505 4996 4100 4127 4245 4389 4701 4702 4703)
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "stb_image.h"

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace imageloader
{
    namespace
    {
        // stb_image keeps the last failure reason in a process-wide buffer, so
        // concurrent decodes would race on it and on the shared error text.
        // Serialising the entry points costs nothing next to a tile decode and
        // keeps the reported reason truthful under the worker pool.
        std::mutex& StbMutex()
        {
            static std::mutex mutex;
            return mutex;
        }
    } // namespace

    bool StbAvailable()
    {
        return true;
    }

    bool StbInfo(const uint8_t* data, size_t size, uint32_t& width,
        uint32_t& height, uint32_t& components, std::string& error)
    {
        std::lock_guard<std::mutex> lock(StbMutex());
        if (data == nullptr || size == 0 || size > static_cast<size_t>(INT_MAX))
        {
            error = "invalid encoded image buffer";
            return false;
        }
        int w = 0;
        int h = 0;
        int c = 0;
        if (!stbi_info_from_memory(data, static_cast<int>(size), &w, &h, &c))
        {
            const char* why = stbi_failure_reason();
            error = why != nullptr ? why : "unrecognized image data";
            return false;
        }
        if (w <= 0 || h <= 0 || c <= 0)
        {
            error = "image header has invalid dimensions";
            return false;
        }
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);
        components = static_cast<uint32_t>(c);
        return true;
    }

    bool StbDecodeJpegRgba16(const uint8_t* data, size_t size, uint32_t& width,
        uint32_t& height, std::vector<uint16_t>& rgba, std::string& error)
    {
        std::lock_guard<std::mutex> lock(StbMutex());
        if (data == nullptr || size == 0 || size > static_cast<size_t>(INT_MAX))
        {
            error = "invalid JPEG buffer";
            return false;
        }
        int w = 0;
        int h = 0;
        int c = 0;
        stbi_uc* pixels = stbi_load_from_memory(data, static_cast<int>(size),
            &w, &h, &c, 4);
        if (pixels == nullptr)
        {
            const char* why = stbi_failure_reason();
            error = why != nullptr ? why : "JPEG decode failed";
            return false;
        }
        if (w <= 0 || h <= 0)
        {
            stbi_image_free(pixels);
            error = "JPEG decode returned invalid dimensions";
            return false;
        }
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        rgba.resize(count);
        for (size_t i = 0; i < count; ++i)
            rgba[i] = static_cast<uint16_t>(pixels[i]) * 257u;
        stbi_image_free(pixels);
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);
        return true;
    }

    bool StbDecodeImageRgba16(const uint8_t* data, size_t size, bool sixteen_bit,
        uint32_t& width, uint32_t& height, std::vector<uint16_t>& rgba,
        std::string& error)
    {
        std::lock_guard<std::mutex> lock(StbMutex());
        if (data == nullptr || size == 0 || size > static_cast<size_t>(INT_MAX))
        {
            error = "invalid encoded image buffer";
            return false;
        }
        int w = 0;
        int h = 0;
        int c = 0;
        if (sixteen_bit)
        {
            stbi_us* pixels = stbi_load_16_from_memory(data, static_cast<int>(size),
                &w, &h, &c, 4);
            if (pixels == nullptr)
            {
                const char* why = stbi_failure_reason();
                error = why != nullptr ? why : "image decode failed";
                return false;
            }
            if (w <= 0 || h <= 0)
            {
                stbi_image_free(pixels);
                error = "image decode returned invalid dimensions";
                return false;
            }
            const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
            rgba.resize(count);
            std::memcpy(rgba.data(), pixels, count * sizeof(uint16_t));
            stbi_image_free(pixels);
            width = static_cast<uint32_t>(w);
            height = static_cast<uint32_t>(h);
            return true;
        }
        stbi_uc* pixels = stbi_load_from_memory(data, static_cast<int>(size),
            &w, &h, &c, 4);
        if (pixels == nullptr)
        {
            const char* why = stbi_failure_reason();
            error = why != nullptr ? why : "image decode failed";
            return false;
        }
        if (w <= 0 || h <= 0)
        {
            stbi_image_free(pixels);
            error = "image decode returned invalid dimensions";
            return false;
        }
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        rgba.resize(count);
        for (size_t i = 0; i < count; ++i)
            rgba[i] = static_cast<uint16_t>(pixels[i]) * 257u;
        stbi_image_free(pixels);
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);
        return true;
    }
} // namespace imageloader
