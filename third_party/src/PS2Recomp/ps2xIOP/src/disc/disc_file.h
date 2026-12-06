#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace ps2x::iop::disc_detail
{
    class DiscFile
    {
    public:
        explicit DiscFile(const std::filesystem::path &path)
#ifdef _WIN32
            : file_(_wfopen(path.c_str(), L"rb"), std::fclose)
#else
            : file_(std::fopen(path.c_str(), "rb"), std::fclose)
#endif
        {
            if (!file_)
                throw std::runtime_error("could not open the disc file");
            if (seek(0, SEEK_END) != 0)
                throw std::runtime_error("could not seek to the end of the disc file");
#ifdef _WIN32
            const auto end = _ftelli64(file_.get());
#else
            static_assert(sizeof(off_t) >= 8, "disc images require 64-bit file offsets");
            const auto end = ftello(file_.get());
#endif
            if (end < 0)
                throw std::runtime_error("could not measure the disc file");
            size_ = static_cast<uint64_t>(end);
        }

        uint64_t size() const { return size_; }

        size_t read_at(uint64_t offset, void *dst, size_t bytes)
        {
            if (offset > size_ || seek(static_cast<int64_t>(offset), SEEK_SET) != 0)
                return 0;
            return std::fread(dst, 1, bytes, file_.get());
        }

        void read(uint64_t offset, void *dst, size_t bytes)
        {
            if (bytes && read_at(offset, dst, bytes) != bytes)
                throw std::runtime_error("short read from the disc file");
        }

    private:
        int seek(int64_t offset, int origin)
        {
#ifdef _WIN32
            return _fseeki64(file_.get(), offset, origin);
#else
            return fseeko(file_.get(), static_cast<off_t>(offset), origin);
#endif
        }

        std::unique_ptr<std::FILE, decltype(&std::fclose)> file_;
        uint64_t size_ = 0;
    };
}
