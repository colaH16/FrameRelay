#include "profile_writer.hpp"
#include "profile.hpp"
#include "packet_trace.hpp"
#include "early_window_trace.hpp"
#include "frame_trace.hpp"
#include "gpu_trace.hpp"
#include "wgc_trace.hpp"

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

File create_log(const GUID& id, const wchar_t* suffix)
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

    wchar_t name[40]{};
    if (!StringFromGUID2(id, name, 40))
        return file;
    const auto path = dir / (std::wstring(name) + suffix);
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

struct PacketWriter {
    PacketQueue<4096> queue;
    std::atomic<bool> running{false};
    std::thread thread;
    ~PacketWriter() {
        if (thread.joinable()) {
            queue.finish();
            thread.join();
        }
    }
};
std::unique_ptr<PacketWriter> packets;

bool write_text(HANDLE file, const std::string& text) noexcept {
    DWORD n=0;
    return WriteFile(file,text.data(),static_cast<DWORD>(text.size()),&n,nullptr)
        && n==text.size();
}

template<class Queue>
struct TraceWriter {
    Queue queue;
    std::atomic<bool> running{false};
    std::thread thread;
    ~TraceWriter() {
        if (thread.joinable()) {
            queue.finish();
            thread.join();
        }
    }
};
std::unique_ptr<TraceWriter<FrameQueue<4096>>> frames;
std::unique_ptr<TraceWriter<GpuQueue<8192>>> gpu;
std::unique_ptr<TraceWriter<WgcQueue>> wgc;
std::unique_ptr<TraceWriter<EarlyWindowQueue>> early_window;
const std::shared_ptr<WgcChannel> no_channel;

// Each optional sidecar has its own failure boundary and cannot fill the
// summary queue or stop the other. Senders start only after initialization.
void start_packets(const GUID& id) noexcept {
    try {
        auto trace=create_log(id,L".packets.tsv");
        if (!trace || !write_text(trace.get(),packet_header())) return;
        auto worker=std::make_unique<PacketWriter>();
        worker->running.store(true);
        worker->thread=std::thread([p=worker.get(),file=std::move(trace)] {
            try {
                p->queue.drain([&](const std::string& text) {
                    return write_text(file.get(),text);
                });
            } catch (...) {}
            p->running.store(false);
        });
        packets=std::move(worker);
    } catch (...) {}
}

template<class Queue>
void start_trace(const GUID& id,const wchar_t* suffix,std::string (*columns)(),
                 std::unique_ptr<TraceWriter<Queue>>& target) noexcept {
    try {
        auto trace=create_log(id,suffix);
        const auto header=columns();
        if (!trace || !write_text(trace.get(),header)) return;
        auto worker=std::make_unique<TraceWriter<Queue>>();
        worker->running.store(true);
        worker->thread=std::thread([p=worker.get(),file=std::move(trace),used=header.size()] {
            try {
                p->queue.drain([&](const std::string& text) {
                    return write_text(file.get(),text);
                },used);
            } catch (...) {}
            p->running.store(false);
        });
        target=std::move(worker);
    } catch (...) {}
}
}

void start_writer(bool frame_trace, bool gpu_trace, bool wgc_trace, bool early_window_trace) noexcept
{
    if (writer)
        return;
    try {
        GUID id{};
        if (FAILED(CoCreateGuid(&id))) return;
        auto file = create_log(id,L".csv");
        if (!file)
            return;
        auto next = std::make_unique<Writer>();
        next->start([file = std::move(file)](const std::string& line) {
            return write_text(file.get(),line);
        });
        if (!next->running.load()) return;
        writer = std::move(next);
        start_packets(id);
        if (frame_trace) start_trace(id,L".frames.tsv",frame_header,frames);
        if (gpu_trace) start_trace(id,L".gpu.tsv",gpu_header,gpu);
        if (wgc_trace) start_trace(id,L".wgc.tsv",wgc_header,wgc);
        if (early_window_trace) start_trace(id,L".early.tsv",early_window_header,early_window);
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

bool tracing_packets() noexcept
{
    return packets && packets->running.load();
}

void enqueue_packet(const Packet& packet) noexcept
{
    if (tracing_packets()) packets->queue.push(packet);
}

bool tracing_frames() noexcept
{
    return frames && frames->running.load();
}

void enqueue_frame(const FrameTick& tick) noexcept
{
    if (tracing_frames()) frames->queue.push(tick);
}

bool tracing_gpu() noexcept
{
    return gpu && gpu->running.load();
}

void enqueue_gpu(const GpuEvent& event) noexcept
{
    if (tracing_gpu()) gpu->queue.push(event);
}

bool tracing_wgc() noexcept
{
    return wgc && wgc->running.load();
}

const std::shared_ptr<WgcChannel>& wgc_channel() noexcept
{
    return tracing_wgc() ? wgc->queue.channel() : no_channel;
}

bool tracing_early_window() noexcept
{
    return early_window && early_window->running.load();
}

EarlyWindowQueue* early_window_queue() noexcept
{
    return tracing_early_window() ? &early_window->queue : nullptr;
}

void stop_writer() noexcept
{
    early_window.reset();
    wgc.reset();
    gpu.reset();
    frames.reset();
    packets.reset();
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
        if (enabled() || writer || tracing_wgc() || wgc_channel() || early_window_queue() || tracing_ticks())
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
