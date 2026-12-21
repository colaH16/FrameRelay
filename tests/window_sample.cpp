#include "../windows/window_sample.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; std::abort(); } } while(false)
using namespace fr::capture;
struct Frame {
    static inline int held=0;
    int id=0;
    Frame(std::nullptr_t) {}
    explicit Frame(int i) : id(i) { ++held; }
    Frame(Frame&& f) noexcept : id(std::exchange(f.id,0)) {}
    Frame& operator=(Frame&& f) noexcept {
        CHECK(!id);
        id=std::exchange(f.id,0);
        return *this;
    }
    void Close() { CHECK(id); id=0; --held; }
    explicit operator bool() const { return id!=0; }
};
int main() {
    // AC-031. An arrival before the tick survives an empty final poll,
    // and a later arrival replaces it. There is never a second queue.
    for (unsigned fps:{1u,60u,120u,240u}) {
        const uint64_t due=1'000'000'000/fps;
        CHECK(!can_prepare(due,due));
        CHECK(!can_prepare(due-100'000,due));
        CHECK(can_prepare(due-1'000'000,due));
        CHECK(can_prepare(0,due)==(fps!=1));
        for (int at_tick=0;at_tick<3;++at_tick) {
            Latest<Frame> q;
            uint64_t pulled=0, replaced=0;
            int input=0;
            q.drain([&]()->Frame { if (input<2) return Frame(++input); return nullptr; },pulled,replaced);
            CHECK(Frame::held==1);
            q.drain([&]()->Frame { if (input<2+at_tick) return Frame(++input); return nullptr; },pulled,replaced);
            auto chosen=q.take();
            CHECK(chosen.id==2+at_tick && pulled==uint64_t(input) && replaced+1==pulled);
            chosen.Close();
            q.drain([]()->Frame { return nullptr; },pulled,replaced);
            CHECK(!q.take());
        }
    }
    // AC-031/034. Fast producers, a failing read and destruction on source change.
    {
        Latest<Frame> q;
        uint64_t count=0, replaced=0;
        q.drain([] { return Frame(1); },count,replaced);
        CHECK(count==8 && replaced==7 && Frame::held==1);
        try {
            q.drain([]()->Frame { throw std::runtime_error("read"); },count,replaced);
            CHECK(false);
        } catch (const std::runtime_error&) { q.clear(); }
        CHECK(!Frame::held && !q.take());
        q.drain([] { return Frame(1); },count,replaced);
    }
    CHECK(!Frame::held);
}
