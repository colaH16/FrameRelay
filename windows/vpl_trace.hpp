#pragma once
// AC-167. Portable part of the oneVPL stage trace: numbers, line format, order
// and failure handling. No Windows or Intel headers, so that tests cover it on
// any system. The meaning of the stages is in docs/vpl-trace.md.
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace fr41::vpl {

// Every step has an even number. The number after it means that the step came
// back, with its status. 1 to 9 belong to the caller of query_vpl.
namespace stage {

struct List { unsigned enumerate, release, rest; };

inline constexpr unsigned
    query=10,        // All of query_vpl, cleanup included.
    adapter=12,      // D3D11 and DXGI checks of the given device.
    folder=14,       // Lookup of the driver package folder.
    file=16,         // Opening and checking the runtime file.
    load=18,         // LoadLibraryExW
    module_path=20,  // Path of the loaded module.
    functions=22;    // GetProcAddress for all functions.
inline constexpr List general{24,26,28}, extended{30,32,34};
inline constexpr unsigned
    read=36,         // Reading both lists and choosing an entry.
    initialize=38,   // MFXInitialize
    version=40,      // MFXQueryVersion
    set_handle=42,   // MFXVideoCORE_SetHandle
    get_handle=44,   // MFXVideoCORE_GetHandle
    implementation=46, // MFXQueryIMPL
    platform=48,     // MFXVideoCORE_QueryPlatform
    query_color=50,  // MFXVideoENCODE_Query, the real request.
    query_plain=52,  // The same without color.
    release_device=54, // Reference that came from MFXVideoCORE_GetHandle.
    close=56,        // MFXClose
    removed=58,      // GetDeviceRemovedReason
    unload=60,       // FreeLibrary
    kept=62,         // Not unloaded, since MFXClose failed. Has no return.
    unfinished=99;   // A step was left without a result. The status is its number.

} // namespace stage

// A failure without an error number of its own must not look like success.
constexpr int fail_code(int code) { return code ? code : -1; }

struct Line {
    char text[64]{};
    std::size_t size=0;
};

// SEQUENCE STAGE STATUS TICKS, tab-separated. At most 55 characters.
inline Line format_mark(std::uint32_t sequence,unsigned stage,int status,std::int64_t ticks) noexcept
{
    Line line;
    char* at=line.text;
    const auto put=[&](auto value,char separator) {
        at=std::to_chars(at,std::end(line.text)-1,value).ptr;
        *at++=separator;
    };
    put(sequence,'\t');
    put(stage,'\t');
    put(status,'\t');
    put(ticks,'\n');
    line.size=static_cast<std::size_t>(at-line.text);
    return line;
}

// Output has open(), write(text,size) and ticks(), all noexcept. write must hand
// over the whole line before it returns. Nothing is buffered here. The first
// failure ends the trace, so that what exists is complete up to its last line.
template <class Output> class Trace {
public:
    constexpr Trace()=default;
    constexpr explicit Trace(Output output) : output_(output) {}

    // Whether an output exists and took every mark so far.
    bool valid() noexcept {
        if (!opened_) {
            opened_=true;
            good_=output_.open();
        }
        return good_;
    }
    void mark(unsigned stage,int status) noexcept {
        if (!valid()) return;
        const Line line=format_mark(sequence_+1,stage,status,output_.ticks());
        good_=output_.write(line.text,line.size);
        if (good_) ++sequence_;
    }

private:
    Output output_{};
    std::uint32_t sequence_=0;
    bool opened_=false, good_=false;
};

// Marks the start of a step. Only done() marks its return. A step that is left
// in any other way, such as by an exception, is marked as unfinished instead.
class Step {
public:
    using Mark=void(*)(unsigned,int) noexcept;

    Step(Mark mark,unsigned stage) noexcept : mark_(mark), stage_(stage) { mark_(stage_,0); }
    ~Step() { if (!done_) mark_(stage::unfinished,static_cast<int>(stage_)); }
    Step(const Step&)=delete;
    Step& operator=(const Step&)=delete;

    void done(int status) noexcept {
        if (done_) return;
        done_=true;
        mark_(stage_+1,status);
    }

private:
    Mark mark_;
    unsigned stage_;
    bool done_=false;
};

} // namespace fr41::vpl
