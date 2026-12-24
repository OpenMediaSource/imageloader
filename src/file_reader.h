#ifndef IMAGELOADER_FILE_READER_H
#define IMAGELOADER_FILE_READER_H

#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace imageloader
{
    class FileReader
    {
    public:
        ~FileReader();

        static bool Open(const std::string& utf8_path, uint64_t& file_size,
            std::unique_ptr<FileReader>& out, std::string& error);

        uint64_t Size() const { return size_; }
        bool ReadAt(uint64_t offset, void* dst, size_t bytes, std::string& error);
        bool ReadVector(uint64_t offset, uint64_t bytes, std::vector<uint8_t>& out,
            std::string& error);

    private:
        FileReader(std::FILE* fp, uint64_t size) : fp_(fp), size_(size) {}

        std::FILE* fp_ = nullptr;
        uint64_t size_ = 0;
        std::mutex mutex_;
    };
} // namespace imageloader

#endif // IMAGELOADER_FILE_READER_H
