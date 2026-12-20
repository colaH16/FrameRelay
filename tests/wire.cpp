#include "../common/wire.hpp"
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while(false)
int main() {
    // AC-002 Reject wildcard, broadcast and public endpoints.
    CHECK(fr::private_ip(0x0a000001) && fr::private_ip(0xac1ffffe) && fr::private_ip(0xc0a80002));
    CHECK(!fr::private_ip(0) && !fr::private_ip(0xffffffff) && !fr::private_ip(0xac200001));
    // AC-003 Beam v210, tightly packed even at widths not divisible by six.
    static_assert(fr::stride(3440)==9184 && fr::stride(1920)==5120);
    fr::Header v{fr::signature,fr::Video,9184*1440,3440,1440,1,1,0};
    CHECK(fr::valid(v));
    --v.size; CHECK(!fr::valid(v));
    v.width=0xffffffff; CHECK(!fr::valid(v));
    fr::Header a{fr::signature,fr::Audio,800*32,0,0,800,1,0};
    CHECK(fr::valid(a));
    a.size=800*8; CHECK(!fr::valid(a));
    a.frames=0x80000001; a.size=32; CHECK(!fr::valid(a));
    CHECK(!fr::valid({fr::signature,fr::Error,1025,0,0,0,0,0}));
    CHECK(!fr::valid({0,fr::Audio,32,0,0,1,1,0}));
    // AC-004 Preserve native dimensions at 60 fps or explicitly reject.
    CHECK(fr::supported(3440,1440) && fr::supported(2560,1440));
    CHECK(!fr::supported(3840,2160) && !fr::supported(0,0));
    CHECK(!fr::supported(3840,1600)); // 61 frames with jitter exceed the budget
    fr::Budget budget;
    for (unsigned t=0;t<180*60;++t) {
        auto now=uint64_t(t)*1'000'000'000/60;
        CHECK(budget.accept(now,9184*1440+40));
        CHECK(budget.accept(now,800*32+40));
    }
    fr::Budget peak;
    CHECK(peak.accept(0,1'000'000'000));
    CHECK(!peak.accept(999'999'999,1));
    CHECK(peak.accept(1'000'000'000,1));
    std::cout << "wire checks passed\n";
}
