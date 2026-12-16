#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace mmAAC::detail {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline void fail_io(const char* message) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), message);
}

inline void write_all(HANDLE handle, std::span<const u8> bytes) {
    while (!bytes.empty()) {
        const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1u << 28));
        DWORD written{};
        if (!WriteFile(handle, bytes.data(), size, &written, nullptr)) fail_io("Output write failed");
        if (written == 0) throw std::runtime_error("Incomplete output write");
        bytes = bytes.subspan(written);
    }
}

// 一時ファイルを排他的に作り，確定するまで既存の出力を保つ。
class AtomicOutput {
public:
    explicit AtomicOutput(const std::filesystem::path& output) : target_(output) {
        if (target_.empty()) throw std::invalid_argument("Output file name is empty");
        const auto attributes = GetFileAttributesW(target_.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES) {
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) throw std::runtime_error("Output is a folder");
            if (attributes & FILE_ATTRIBUTE_READONLY) throw std::runtime_error("Output is read-only");
        } else {
            // 長い入力を読み終わってからファイル名の誤りに気づくのを防ぐ。
            switch (GetLastError()) {
            case ERROR_PATH_NOT_FOUND: throw std::runtime_error("Output folder not found");
            case ERROR_BAD_PATHNAME:
            case ERROR_INVALID_NAME:
            case ERROR_FILENAME_EXCED_RANGE: throw std::invalid_argument("Invalid output file name");
            }
        }
        static std::atomic<u32> sequence{};
        for (unsigned i = 0; i < 256; ++i) {
            temporary_ = target_.parent_path() /
                         (L".aac-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".tmp");
            if (temporary_ == target_) continue;
            handle_ = CreateFileW(temporary_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) return;
            switch (GetLastError()) {
            case ERROR_FILE_EXISTS:
            case ERROR_ALREADY_EXISTS: break;
            case ERROR_PATH_NOT_FOUND: throw std::runtime_error("Output folder not found");
            case ERROR_ACCESS_DENIED: throw std::runtime_error("Output folder access denied");
            default: fail_io("Cannot create output");
            }
        }
        throw std::runtime_error("Cannot create temporary output");
    }
    AtomicOutput(const AtomicOutput&) = delete;
    AtomicOutput& operator=(const AtomicOutput&) = delete;
    ~AtomicOutput() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        if (!temporary_.empty()) DeleteFileW(temporary_.c_str());
    }
    void write(std::span<const u8> bytes) {
        check_open();
        // 小さい音声パケットをまとめる。末尾の大きな索引は直接ファイルに渡す。
        if (bytes.size() > buffer_.size() - used_) flush();
        if (bytes.size() >= buffer_.size()) {
            write_direct(bytes);
            return;
        }
        std::copy(bytes.begin(), bytes.end(), buffer_.begin() + used_);
        used_ += bytes.size();
    }
    void seek(u64 position) {
        check_open();
        if (position > static_cast<u64>(std::numeric_limits<LONGLONG>::max()))
            throw std::out_of_range("Output position exceeds file size limit");
        flush();
        LARGE_INTEGER value{};
        value.QuadPart = static_cast<LONGLONG>(position);
        if (!SetFilePointerEx(handle_, value, nullptr, FILE_BEGIN)) fail_io("Output seek failed");
    }
    void commit() {
        check_open();
        flush();
        if (!FlushFileBuffers(handle_)) fail_io("Output flush failed");
        if (!CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE))) fail_io("Cannot close output");
        if (!MoveFileExW(temporary_.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING))
            fail_io("Cannot replace output");
        temporary_.clear();
    }

private:
    void check_open() const {
        if (handle_ == INVALID_HANDLE_VALUE) throw std::logic_error("Output is closed");
    }
    void write_direct(std::span<const u8> bytes) {
        try {
            write_all(handle_, bytes);
        } catch (...) {
            // 一部だけ書かれた場合に，再試行や確定で破損ファイルを残さない。
            CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE));
            throw;
        }
    }
    void flush() {
        write_direct(std::span(buffer_).first(used_));
        used_ = 0;
    }
    std::array<u8, 64 * 1024> buffer_;
    std::size_t used_{};
    std::filesystem::path target_, temporary_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};
}
