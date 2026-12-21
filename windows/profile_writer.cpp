#include "profile_writer.hpp"
#include "profile.hpp"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace fr::perf {
namespace {
using File = std::unique_ptr<void, decltype(&CloseHandle)>;

File create_csv()
{
    PWSTR raw = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw);
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> folder(raw, CoTaskMemFree);
    File file(nullptr, CloseHandle);
    if (FAILED(hr) || !folder)
        return file;

    std::filesystem::path dir(folder.get());
    if (!dir.is_absolute() || GetDriveTypeW(dir.root_path().c_str()) != DRIVE_FIXED)
        return file;
    for (const auto name : {L"FrameRelay", L"Diagnostics"}) {
        dir /= name;
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return file;
        const DWORD attrs = GetFileAttributesW(dir.c_str());
        if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
            return file;
    }

    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 40))
        return file;
    const auto path = dir / (std::wstring(name) + L".csv");
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE)
        file.reset(handle);
    return file;
}

// One producer publishes complete rows. The consumer releases each slot
// after formatting it. Shutdown marks the final count and drains the queue.
struct Writer {
    static constexpr uint64_t finished = uint64_t{1} << 63;
    std::array<Row, 32> rows{};
    std::atomic<uint64_t> published{0}, consumed{0};
    std::atomic<bool> running{false};
    std::thread thread;
    uint64_t dropped=0; // Producer only.

    template<class Output>
    void start(Output sink)
    {
        if (!sink(csv_header()))
            return;
        thread = std::thread([this, write = std::move(sink)] {
            try {
                for (uint64_t i = 0; ; ++i) {
                    while (published.load() == i)
                        published.wait(i);
                    if (published.load() == (finished | i))
                        return;
                    const auto line = csv_row(rows[i % rows.size()]);
                    consumed.store(i + 1);
                    if (!write(line))
                        break;
                }
            } catch (...) {
                // Allocation or formatting failure disables diagnostics only.
            }
            running.store(false);
        });
        running.store(true);
    }

    void push(const Row& row) noexcept
    {
        const auto i = published.load();
        if (i - consumed.load() >= rows.size()) {
            ++dropped;
            return;
        }
        rows[i % rows.size()] = row;
        rows[i % rows.size()].dropped_rows=std::exchange(dropped,0);
        published.store(i + 1);
        published.notify_one();
    }

    ~Writer()
    {
        if (thread.joinable()) {
            published.fetch_or(finished);
            published.notify_one();
            thread.join();
        }
    }
};

std::unique_ptr<Writer> writer;
}

void start_writer() noexcept
{
    if (writer)
        return;
    try {
        auto file = create_csv();
        if (!file)
            return;
        auto next = std::make_unique<Writer>();
        next->start([file = std::move(file)](const std::string& line) {
            DWORD n = 0;
            return WriteFile(file.get(), line.data(), static_cast<DWORD>(line.size()), &n, nullptr)
                && n == line.size();
        });
        if (next->running.load())
            writer = std::move(next);
    } catch (...) {
        // No output file or worker is required to stream.
    }
}

bool enabled() noexcept
{
    return writer && writer->running.load();
}

void enqueue(const Row& row) noexcept
{
    if (enabled())
        writer->push(row);
}

void stop_writer() noexcept
{
    writer.reset();
}

// AC-030. Exercise the real queue with memory sinks only.
bool writer_self_test() noexcept
{
    if (writer)
        return false;
    try {
        Row row{};
        enqueue(row);
        if (enabled() || writer)
            return false;

        std::string output;
        {
            Writer ok;
            ok.start([&](const std::string& line) { output += line; return true; });
            ok.push(row);
            ++row.index;
            ok.push(row);
        }
        if (output != csv_header() + csv_row(Row{}) + csv_row(row))
            return false;

        Writer failed;
        failed.start([](const std::string&) { return false; });
        if (failed.running.load())
            return false;

        unsigned writes = 0;
        {
            Writer full;
            full.start([&](const std::string&) { return ++writes == 1; });
            full.push(row);
            full.push(row);
        }
        return writes == 2;
    } catch (...) {
        return false;
    }
}
}
