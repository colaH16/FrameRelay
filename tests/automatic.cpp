#include "../windows/automatic.hpp"
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while(false)

// AC-022/023. Drive the production source switch without Windows or a GPU.
struct Fake {
    static inline int desktops=0, windows=0;
    static inline bool fail=false, stalled=false, wrong_size=false;
    static inline bool frame_error=false, logic_error=false;
    bool app=false, packed=false;
    Fake() { ++desktops; }
    explicit Fake(void*) : app(true) {
        ++windows;
        if (fail) throw std::runtime_error("Private Title C:/secret/app.exe");
    }
    uint32_t width() const { return app && wrong_size ? 320 : 3440; }
    uint32_t height() const { return 1440; }
    bool hdr() const { return true; }
    bool source_current() const { return !fail; }
    void set_packed420(bool value) { packed=value; }
    void next(std::vector<uint8_t>& pixels) {
        if (logic_error) throw std::logic_error("Private Title C:/secret/app.exe");
        if (frame_error)
            throw automatic::CaptureError("Polling failed",0x80070005u);
        if (!stalled) pixels.assign(1,uint8_t(app?2:1));
    }
};

int main() {
    using namespace automatic;
    // AC-022. A full client is different from a maximized or shifted one.
    CHECK(covers(0,0,3440,1440,0,0,3440,1440));
    CHECK(covers(-1920,120,0,1200,-1920,120,0,1200));
    CHECK(!covers(0,0,3440,1400,0,0,3440,1440));
    CHECK(!covers(0,32,3440,1440,0,0,3440,1440));
    CHECK(!covers(3440,0,6880,1440,0,0,3440,1440));
    CHECK(!covers(0,0,0,0,0,0,0,0));
    Selector s;
    const Target a{101,123}, b{102,123}, reused{102,456};
    constexpr auto ms=1'000'000ULL;
    CHECK(!s.update(Scene::Uncertain,{},false,0));
    CHECK(s.update(Scene::Desktop,{},false,0) && !s.target);
    CHECK(s.update(Scene::Uncertain,{},false,1*ms) && !s.target);
    CHECK(s.update(Scene::Ignore,{},false,1*ms) && !s.target);
    CHECK(s.update(Scene::Fullscreen,a,false,2*ms) && s.target==a);
    CHECK(s.update(Scene::Ignore,{},true,500*ms) && s.target==a);
    CHECK(s.update(Scene::Uncertain,{},true,550*ms) && s.target==a);
    CHECK(s.update(Scene::Desktop,{},true,600*ms) && s.target==a);
    CHECK(s.update(Scene::Fullscreen,a,true,650*ms) && s.target==a);
    CHECK(s.update(Scene::Fullscreen,b,true,660*ms) && s.target==b);
    CHECK(s.update(Scene::Fullscreen,reused,false,670*ms) && s.target==reused);
    CHECK(s.update(Scene::Desktop,{},true,700*ms) && s.target==reused);
    CHECK(s.update(Scene::Desktop,{},true,900*ms) && !s.target);
    CHECK(s.update(Scene::Fullscreen,a,false,950*ms));
    CHECK(!s.update(Scene::Desktop,{},false,960*ms));
    CHECK(s.update(Scene::Desktop,{},false,1200*ms) && !s.target);
    // AC-023. Capture failure does not authorize the desktop.
    CHECK(s.update(Scene::Fullscreen,a,false,1300*ms));
    Retry retry;
    retry.pause(a,1300*ms);
    CHECK(retry.waiting(s.target,2100*ms) && s.target==a);
    CHECK(!retry.waiting(b,2100*ms) && !retry.waiting(a,2300*ms));
    CHECK(s.update(Scene::Fullscreen,a,true,2400*ms) && s.target==a);
    CHECK(!s.update(Scene::Ignore,{},std::nullopt,2600*ms) && s.target==a);
    CHECK(!s.update(Scene::Ignore,{},std::nullopt,3200*ms) && s.target==a);
    CHECK(s.update(Scene::Ignore,{},true,3400*ms) && s.target==a);
    CHECK(!s.update(Scene::Ignore,{},false,3500*ms) && s.target==a);
    CHECK(s.update(Scene::Ignore,{},false,3700*ms) && !s.target);
    Selector live;
    Video<Fake> video(std::make_unique<Fake>(),true);
    Target focus{};
    uint64_t ns=ms;
    bool automatic_capture=true;
    auto select=[&] {
        if (!automatic_capture) return live.display_only();
        return live.update(focus?Scene::Fullscreen:Scene::Desktop,focus,false,ns);
    };
    auto poll=[&](uint64_t t) { ns=t*ms; return video.poll(live,select,ns,true); };
    CHECK(poll(1)==Result::Picture && video.image[0]==1);
    focus=a; // Switch between readback and send.
    CHECK(!video.matches(live,select) && !video.driver && video.image.empty());
    Fake::fail=true;
    CHECK(poll(5)==Result::Blocked && video.image.empty() && Fake::windows==1);
    // AC-028. Ordinary exception text must never enter the tray or OBS log.
    CHECK(video.notice()=="App capture paused - open. Retrying.");
    auto unknown=[] { return false; };
    CHECK(video.poll(live,unknown,6*ms,false)==Result::Blocked);
    CHECK(video.reason=="target lookup");
    CHECK(poll(1004)==Result::Blocked && Fake::windows==1 && Fake::desktops==1);
    CHECK(video.reason=="open");
    Fake::fail=false;
    CHECK(poll(1005)==Result::Picture && video.image[0]==2 && video.driver->packed);
    CHECK(video.reason.empty());
    Fake::fail=true;
    CHECK(poll(1050)==Result::Blocked && video.image.empty());
    CHECK(video.reason=="source check");
    Fake::fail=false;
    focus=b;
    Fake::wrong_size=true;
    CHECK(poll(1100)==Result::Blocked && !video.driver);
    CHECK(video.reason=="setup - Item size 320x1440, expected 3440x1440");
    Fake::wrong_size=false;
    Fake::stalled=true;
    CHECK(poll(2100)==Result::Pending && video.image.empty());
    CHECK(poll(5100)==Result::Blocked && Fake::desktops==1);
    CHECK(video.reason=="first frame timeout (3s)");
    Fake::stalled=false;
    CHECK(poll(6100)==Result::Picture && video.image[0]==2);
    focus={};
    CHECK(poll(6150)==Result::Pending && video.image.empty());
    CHECK(poll(6400)==Result::Picture && video.image[0]==1 && Fake::desktops==2);
    // AC-024. A failed app does not imply permission to send the desktop.
    // Explicitly disabling the option exits the retry without waiting.
    focus=a;
    Fake::fail=true;
    CHECK(poll(6600)==Result::Blocked && video.image.empty());
    automatic_capture=false;
    Fake::fail=false;
    CHECK(poll(6610)==Result::Picture && video.image[0]==1 && !video.opened);
    CHECK(poll(6700)==Result::Picture && !live.target);
    automatic_capture=true;
    CHECK(poll(6710)==Result::Picture && video.image[0]==2 && video.opened==a);
    automatic_capture=false;
    CHECK(!video.matches(live,select) && video.image.empty());
    CHECK(poll(6720)==Result::Picture && video.image[0]==1);
    // AC-028. HRESULT survives the retry interval but never leaks to a new clip.
    automatic_capture=true;
    Fake::frame_error=true;
    CHECK(poll(7000)==Result::Blocked && video.image.empty());
    CHECK(video.reason=="first frame - Polling failed (HRESULT 0x80070005)");
    CHECK(poll(7999)==Result::Blocked && video.reason.find("80070005")!=std::string::npos);
    Fake::frame_error=false;
    CHECK(poll(8000)==Result::Picture && video.reason.empty() && video.image[0]==2);
    Fake::frame_error=true;
    CHECK(poll(8100)==Result::Blocked && video.reason=="frame - Polling failed (HRESULT 0x80070005)");
    Fake::frame_error=false;
    automatic_capture=false;
    CHECK(poll(8101)==Result::Picture && video.reason.empty() && video.image[0]==1);
    automatic_capture=true;
    Fake::logic_error=true;
    CHECK(poll(8200)==Result::Blocked && video.image.empty());
    CHECK(video.notice()=="App capture paused - first frame. Retrying.");
    Fake::logic_error=false;
    CHECK(poll(9199)==Result::Blocked && video.reason=="first frame");
    CHECK(poll(9200)==Result::Picture && video.reason.empty() && video.image[0]==2);
    std::cout<<"Auto capture checks passed\n";
}
