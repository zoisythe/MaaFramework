#pragma once

#ifdef _WIN32

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <opencv2/core/mat.hpp>

#include "MaaUtils/SafeWindows.hpp"

namespace maa::win32
{
// Protocol v1 has one outstanding request. The client copies each frame before
// issuing another request, so a single slot suffices even when callers keep images.
class SharedImage
{
    struct Close
    {
        void operator()(HANDLE handle) const { CloseHandle(handle); }
    };

    struct Unmap
    {
        void operator()(unsigned char* view) const { UnmapViewOfFile(view); }
    };

public:
    using Handle = std::unique_ptr<void, Close>;

    static Handle create(std::string_view id)
    {
        const auto name = mapping_name(id);
        if (name.empty()) {
            return { };
        }
        Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, capacity, name.c_str()));
        if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS) {
            return { };
        }
        return mapping;
    }

    static SharedImage open(std::string_view id)
    {
        const auto name = mapping_name(id);
        if (name.empty()) {
            return { };
        }
        SharedImage image(Handle(OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str())), FILE_MAP_READ);
        // A named section can reserve address space without committing its pages.
        MEMORY_BASIC_INFORMATION region { };
        if (!image || !VirtualQuery(image.view_.get(), &region, sizeof(region)) || region.State != MEM_COMMIT
            || region.RegionSize < capacity) {
            return { };
        }
        return image;
    }

    SharedImage() = default;

    explicit SharedImage(Handle mapping, DWORD access = FILE_MAP_WRITE)
        : mapping_(std::move(mapping))
        , view_(mapping_ ? static_cast<unsigned char*>(MapViewOfFile(mapping_.get(), access, 0, 0, capacity)) : nullptr)
    {
    }

    explicit operator bool() const { return view_ != nullptr; }

    bool write(const cv::Mat& image, int64_t request_id)
    {
        if (!view_ || image.type() != CV_8UC3 || !fits(image.rows, image.cols)) {
            return false;
        }
        cv::Mat pixels(image.rows, image.cols, CV_8UC3, view_.get() + sizeof(request_id));
        image.copyTo(pixels);
        std::memcpy(view_.get(), &request_id, sizeof(request_id));
        return true;
    }

    bool read(cv::Mat& image, int rows, int cols, int64_t request_id) const
    {
        if (!view_ || !fits(rows, cols) || std::memcmp(view_.get(), &request_id, sizeof(request_id)) != 0) {
            return false;
        }
        image = cv::Mat(rows, cols, CV_8UC3, view_.get() + sizeof(request_id)).clone();
        return true;
    }

private:
    static constexpr DWORD capacity = 32 * 1024 * 1024;

    static bool fits(int rows, int cols)
    {
        return rows > 0 && cols > 0 && static_cast<uint64_t>(rows) * cols * 3 <= capacity - sizeof(int64_t);
    }

    static std::wstring mapping_name(std::string_view id)
    {
        if (id.size() != 64 || id.find_first_not_of("0123456789abcdef") != std::string_view::npos) {
            return { };
        }
        return L"Local\\MaaControllerImage-" + std::wstring(id.begin(), id.end());
    }

    Handle mapping_;
    std::unique_ptr<unsigned char, Unmap> view_;
};
} // namespace maa::win32

#endif
