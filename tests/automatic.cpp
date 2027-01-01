#include "../windows/automatic.hpp"
#include "../windows/client_box.hpp"
#include "../windows/rates.hpp"
#include "../windows/restart.hpp"
#include <algorithm>
#include <future>
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while(false)

// AC-022/023. Drive the production source switch without Windows or a GPU.
struct Fake {
    static inline int desktops=0, windows=0;
    static inline bool fail=false, stalled=false, wrong_size=false;
    static inline bool frame_error=false, logic_error=false;
    static inline bool geometry_changed=false;
    bool app=false, packed=false;
    int cursor=-1, first_cursor=-1;
    bool have_frame=false;
    static inline int alive=0, peak=0;
    static void born() { peak=(std::max)(peak,++alive); }
    Fake() { ++desktops; born(); }
    explicit Fake(void*) : app(true) {
        ++windows;
        if (fail) throw std::runtime_error("Private Title C:/secret/app.exe");
        born();
    }
    ~Fake() { --alive; }
    Fake(const Fake&)=delete;
    Fake& operator=(const Fake&)=delete;
    uint32_t width() const { return app && wrong_size ? 320 : 3440; }
    uint32_t height() const { return 1440; }
    bool hdr() const { return true; }
    bool source_current() const { return !fail; }
    void set_packed420(bool value) { packed=value; }
    void next(std::vector<uint8_t>& pixels) {
        if (!have_frame) first_cursor=cursor;
        have_frame=true;
        if (app && geometry_changed) throw automatic::CaptureError("Client offset changed");
        if (logic_error) throw std::logic_error("Private Title C:/secret/app.exe");
        if (frame_error)
            throw automatic::CaptureError("Polling failed",0x80070005u);
        if (!stalled) pixels.assign(1,uint8_t(app?2:1));
    }
};

int main() {
    using namespace automatic;
    // AC-029. Item dimensions alone do not identify the four margins.
    constexpr Rect screen{0,0,3440,1440};
    constexpr Rect frame{-1,-31,3441,1441}, padded{-8,-38,3448,1448};
    constexpr auto local=client_box(screen,screen,3442,1472,frame,padded);
    static_assert(local && *local==Box{1,31,3441,1471});
    static_assert(local->width()==3440 && local->height()==1440);
    static_assert(local->fits(3442,1472,3456,1472));
    static_assert(!local->fits(3442,1470,3456,1472));
    static_assert(!local->fits(3442,1472,3440,1472));
    static_assert(!local->fits(-1,1472,3456,1472));
    static_assert(client_box(screen,screen,3440,1440,{},{})==Box{0,0,3440,1440});
    static_assert(client_box(screen,screen,3442,1472,{},frame)==local);
    static_assert(!client_box(screen,screen,3442,1472,{},{}));
    static_assert(!client_box(screen,screen,3442,1472,frame,Rect{-2,-30,3440,1442}));
    static_assert(!client_box(screen,screen,3442,1472,Rect{1,-31,3443,1441},{}));
    static_assert(!client_box(screen,screen,3442,1473,frame,padded));
    static_assert(!client_box(screen,screen,3439,1440,frame,{}));
    static_assert(!client_box(Rect{1,0,3441,1440},screen,3440,1440,{},{}));
    static_assert(!client_box(screen,screen,3442,1472,Rect{INT32_MIN,0,INT32_MAX,1},{}));
    // Check every edge and every pixel against a marked synthetic surface.
    // One pixel of border contamination or a shifted row changes the value.
    for (int top=0;top<=32;++top) for (int left=0;left<=2;++left) {
        const Rect outer{-left,-top,3442-left,1472-top};
        const auto box=client_box(screen,screen,3442,1472,outer,outer);
        CHECK(box && box->left==uint32_t(left) && box->top==uint32_t(top));
        CHECK(box->width()==3440 && box->height()==1440);
    }
    constexpr Rect shifted{-100,50,-93,54}, outer{-103,49,-91,58};
    const auto crop=client_box(shifted,shifted,12,9,outer,{});
    CHECK(crop && crop->width()==7 && crop->height()==4 && crop->fits(12,9,12,9));
    uint32_t pixels[9][12]{};
    for (unsigned i=0;i<28;++i) pixels[1+i/7][3+i%7]=i+1;
    for (unsigned i=0;i<28;++i) CHECK(pixels[crop->top+i/7][crop->left+i%7]==i+1);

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
    uint32_t flags=SenderRates::default_cursors;
    int setups=0;
    auto setup=[&](Fake& driver,bool app) {
        ++setups;
        driver.cursor=SenderRates::cursor_enabled(flags,app) ? 1 : 0;
    };
    auto poll=[&](uint64_t t) { ns=t*ms; return video.poll(live,select,ns,true,setup); };
    CHECK(poll(1)==Result::Picture && video.image[0]==1);
    CHECK(video.driver->first_cursor==1 && setups==1);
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
    CHECK(video.reason.empty() && video.driver->first_cursor==0);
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
    // AC-034. A failed WGC poll destroys any deferred error and candidate.
    CHECK(poll(7000)==Result::Blocked && video.image.empty() && !video.driver);
    CHECK(video.reason=="first frame - Polling failed (HRESULT 0x80070005)");
    CHECK(poll(7999)==Result::Blocked && video.reason.find("80070005")!=std::string::npos);
    Fake::frame_error=false;
    CHECK(poll(8000)==Result::Picture && video.reason.empty() && video.image[0]==2);
    Fake::frame_error=true;
    CHECK(poll(8100)==Result::Blocked && !video.driver && video.reason=="frame - Polling failed (HRESULT 0x80070005)");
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
    // AC-029. Offset changes invalidate stale pixels and retry only the app.
    const int old_desktops=Fake::desktops;
    Fake::geometry_changed=true;
    CHECK(poll(9210)==Result::Blocked && video.image.empty() && !video.driver);
    CHECK(video.reason=="frame - Client offset changed");
    Fake::geometry_changed=false;
    CHECK(poll(10209)==Result::Blocked && video.image.empty());
    CHECK(poll(10210)==Result::Picture && video.image[0]==2 && video.reason.empty());
    CHECK(Fake::desktops==old_desktops);
    // AC-130/135. The first frame after a retry, a policy change, or a
    // desktop/app transition must use the selected driver's own setting.
    CHECK(video.driver->first_cursor==0);
    const int previous=setups;
    flags=0;
    CHECK(!video.discard_cursor_change(true,false));
    CHECK(poll(10220)==Result::Picture && setups==previous && video.driver->first_cursor==0);
    flags=2;
    CHECK(video.discard_cursor_change(false,true) && !video.driver && video.image.empty());
    CHECK(poll(10230)==Result::Picture && setups==previous+1 && video.driver->first_cursor==1);
    automatic_capture=false;
    CHECK(poll(10240)==Result::Picture && !video.opened && video.driver->first_cursor==0);
    flags=3;
    CHECK(video.discard_cursor_change(true,false) && video.image.empty());
    CHECK(poll(10250)==Result::Picture && video.driver->first_cursor==1);
    CHECK(!video.discard_cursor_change(false,true));
    automatic_capture=true;
    CHECK(poll(10260)==Result::Picture && video.opened==a && video.driver->first_cursor==1);

    // AC-176. Manual reconnect. The worker is finished by hand, so every poll
    // before that proves that the serving thread does not wait for the open.
    CHECK(!video.can_restart()); // Without a worker there is no reconnect.
    std::promise<Opening<Fake>> job;
    std::unique_ptr<Fake> handed;
    Target asked{};
    int launches=0;
    bool same_color=true;
    video.launch=[&](std::unique_ptr<Fake> old,Target target) {
        ++launches;
        job=std::promise<Opening<Fake>>();
        handed=std::move(old);
        asked=target;
        return job.get_future();
    };
    auto work=[&] {
        job.set_value(open_driver<Fake>(std::move(handed),asked,3440,1440,same_color,true,
            [&](Fake& driver) { driver.cursor=SenderRates::cursor_enabled(flags,bool(asked)) ? 1 : 0; }));
    };
    CHECK(video.can_restart());
    const int desktops=Fake::desktops, windows=Fake::windows;
    video.restart();
    CHECK(video.image.empty() && !video.driver); // No old picture from here on.
    CHECK(poll(10270)==Result::Pending && launches==1 && asked==a && handed);
    CHECK(!video.can_restart() && Fake::windows==windows);
    // Much longer than the 100 ms audio buffer.
    for (uint64_t t=10280;t<11280;t+=100) CHECK(poll(t)==Result::Pending && launches==1);
    Fake::peak=0;
    work();
    CHECK(Fake::alive==1 && Fake::peak==1); // The old driver was closed first.
    CHECK(poll(11290)==Result::Picture && video.image[0]==2 && video.opened==a);
    CHECK(video.driver->first_cursor==1 && video.driver->packed && !video.take_reopen_failure());
    CHECK(Fake::windows==windows+1 && Fake::desktops==desktops);
    video.recovered();

    // A failed app open is reported once, never shows the desktop and is retried
    // on the worker.
    video.restart();
    CHECK(poll(11300)==Result::Pending && launches==2);
    Fake::fail=true;
    work();
    CHECK(poll(11310)==Result::Blocked && video.reason=="open" && video.image.empty());
    CHECK(video.take_reopen_failure() && !video.take_reopen_failure());
    CHECK(poll(12309)==Result::Blocked && launches==2 && Fake::alive==0);
    Fake::fail=false;
    CHECK(poll(12310)==Result::Pending && launches==3 && asked==a);

    // Another target during the open. The late result is never used.
    focus=b;
    CHECK(poll(12320)==Result::Pending && video.opened==b && launches==3);
    work();
    CHECK(poll(12330)==Result::Pending && launches==4 && asked==b && handed && !video.driver);
    work();
    CHECK(poll(12340)==Result::Picture && video.opened==b && video.image[0]==2);
    CHECK(Fake::desktops==desktops && Fake::alive==1);
    video.recovered();

    // The desktop must not end the connection while a reconnect is unfinished.
    automatic_capture=false;
    CHECK(poll(12400)==Result::Picture && video.image[0]==1 && launches==4);
    video.restart();
    CHECK(poll(12410)==Result::Pending && launches==5 && !asked);
    Fake::frame_error=true;
    work();
    CHECK(poll(12420)==Result::Pending && video.reason.empty() && video.take_reopen_failure());
    CHECK(poll(13419)==Result::Pending && launches==5);
    Fake::frame_error=false;
    CHECK(poll(13420)==Result::Pending && launches==6);
    // A cursor setting changed during the open. Open again with the new one.
    flags=2;
    CHECK(!video.discard_cursor_change(false,true) && video.discard_cursor_change(true,false));
    work();
    CHECK(poll(13430)==Result::Pending && launches==7 && !video.driver);
    work();
    CHECK(poll(13440)==Result::Picture && video.image[0]==1 && video.driver->first_cursor==0);
    Fake::frame_error=true; // Before the first picture was sent.
    CHECK(poll(13450)==Result::Pending && video.take_reopen_failure() && video.image.empty());
    Fake::frame_error=false;
    CHECK(poll(14450)==Result::Pending && launches==8);
    work();
    CHECK(poll(14460)==Result::Picture);
    video.recovered();
    // Afterwards the ordinary desktop rule applies again.
    Fake::frame_error=true;
    bool thrown=false;
    try { poll(14470); } catch (const CaptureError&) { thrown=true; }
    CHECK(thrown && !video.driver && !video.take_reopen_failure());
    Fake::frame_error=false;
    CHECK(poll(14480)==Result::Picture && launches==8);

    // The worker itself failed, for example before it could open anything.
    video.restart();
    CHECK(poll(14490)==Result::Pending && launches==9);
    handed.reset();
    job.set_exception(std::make_exception_ptr(std::runtime_error("worker")));
    CHECK(poll(14500)==Result::Pending && video.take_reopen_failure());
    // A new request does not wait for the retry pause.
    CHECK(video.can_restart());
    video.restart();
    CHECK(poll(14510)==Result::Pending && launches==10);
    // HDR changed on its own. The existing reconfiguration takes over.
    same_color=false;
    work();
    CHECK(poll(14520)==Result::Reconfigure && !video.driver && video.image.empty());
    auto nothing=[](Fake&) {};
    CHECK(open_driver<Fake>(nullptr,{},1920,1080,true,false,nothing).reconfigure);
    Fake::wrong_size=true;
    const auto wrong=open_driver<Fake>(nullptr,a,3440,1440,true,false,nothing);
    CHECK(!wrong.driver && !wrong.reconfigure && wrong.target==a &&
          wrong.failure=="setup - Item size 320x1440, expected 3440x1440");
    Fake::wrong_size=false;

    // AC-177. One final answer per accepted request, within the sender's limit.
    fr::Restart request;
    CHECK(!request && !request.expired(UINT64_MAX));
    request.begin(7,ms);
    CHECK(request && !request.expired(ms+fr::restart_limit_ns-1) && request.expired(ms+fr::restart_limit_ns));
    CHECK(request.finish()==7 && !request && !request.finish());
    // Equal local numbers of two pumps are different generations to the peer.
    fr::AudioEpoch epoch;
    CHECK(epoch.update(0)==0 && epoch.update(1)==1 && epoch.update(1)==1);
    CHECK(epoch.update(0)==1 && epoch.update(3)==2);
    epoch.replaced();
    CHECK(epoch.update(0)==2 && epoch.update(3)==3);
    std::cout<<"Auto capture checks passed\n";
}
