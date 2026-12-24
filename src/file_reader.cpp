#include "file_reader.h"

#include <filesystem>

namespace imageloader
{
    FileReader::~FileReader()
    {
        if (fp_ != nullptr)
            std::fclose(fp_);
    }

    bool FileReader::Open(const std::string& utf8_path, uint64_t& file_size,
        std::unique_ptr<FileReader>& out, std::string& error)
    {
        std::FILE* fp = nullptr;
#ifdef _WIN32
        std::error_code ec;
        const std::filesystem::path path = std::filesystem::u8path(utf8_path);
        fp = _wfopen(path.c_str(), L"rb");
#else
        fp = std::fopen(utf8_path.c_str(), "rb");
#endif
        if (fp == nullptr)
        {
            error = "cannot open source file: " + utf8_path;
            return false;
        }
#ifdef _WIN32
        if (_fseeki64(fp, 0, SEEK_END) != 0)
#else
        if (fseeko(fp, 0, SEEK_END) != 0)
#endif
        {
            std::fclose(fp);
            error = "cannot seek source file";
            return false;
        }
#ifdef _WIN32
        const __int64 end = _ftelli64(fp);
#else
        const off_t end = ftello(fp);
#endif
        if (end < 0)
        {
            std::fclose(fp);
            error = "cannot determine source file size";
            return false;
        }
#ifdef _WIN32
        _fseeki64(fp, 0, SEEK_SET);
#else
        fseeko(fp, 0, SEEK_SET);
#endif
        out.reset(new FileReader(fp, static_cast<uint64_t>(end)));
        file_size = static_cast<uint64_t>(end);
        return true;
    }

    bool FileReader::ReadAt(uint64_t offset, void* dst, size_t bytes,
        std::string& error)
    {
        if (bytes == 0)
            return true;
        if (dst == nullptr)
        {
            error = "null read destination";
            return false;
        }
        if (offset > size_ || bytes > size_ - offset)
        {
            error = "read past end of source file";
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
        if (_fseeki64(fp_, static_cast<__int64>(offset), SEEK_SET) != 0)
#else
        if (fseeko(fp_, static_cast<off_t>(offset), SEEK_SET) != 0)
#endif
        {
            error = "cannot seek source file";
            return false;
        }
        const size_t got = std::fread(dst, 1, bytes, fp_);
        if (got != bytes)
        {
            error = "short read from source file";
            return false;
        }
        return true;
    }

    bool FileReader::ReadVector(uint64_t offset, uint64_t bytes,
        std::vector<uint8_t>& out, std::string& error)
    {
        if (bytes > static_cast<uint64_t>(static_cast<size_t>(-1)))
        {
            error = "read size does not fit address space";
            return false;
        }
        // Validate the range before resizing: a malformed container can declare a
        // byte count far past the end of the file, and allocating for it first
        // would turn a bad tag into a multi-gigabyte bump.
        if (offset > size_ || bytes > size_ - offset)
        {
            error = "read past end of source file";
            return false;
        }
        out.resize(static_cast<size_t>(bytes));
        if (bytes == 0)
            return true;
        return ReadAt(offset, out.data(), out.size(), error);
    }
} // namespace imageloader
