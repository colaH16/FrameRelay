// AC-001..003, AC-006, AC-009. Exercise the actual plugin, libobs conversion and audio mixer.
// Headless, loopback only. Never writes an OBS profile.
#include "../common/handshake.hpp"
#include "../common/control.hpp"
#include <obs.h>
#include <util/base.h>
#include <util/platform.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <csignal>
#include <cmath>
#include <string>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

static void trace_click(obs_source_t *, bool);
static void require(bool,const char *);

// AC-096. Observe the actual OBS rebuild signal, independently of reads made
// through obs_source_properties() by these tests.
class PropertyUpdates {
    signal_handler_t *signals;
    std::atomic_uint count{0};
    static void increment(void *data, calldata_t *) {
        ++static_cast<PropertyUpdates *>(data)->count;
    }
public:
    explicit PropertyUpdates(obs_source_t *src) : signals(obs_source_get_signal_handler(src)) {
        signal_handler_connect(signals,"update_properties",increment,this);
    }
    ~PropertyUpdates() { signal_handler_disconnect(signals,"update_properties",increment,this); }
    void reset() { count=0; }
    unsigned value() const { return count.load(); }
};

namespace {
constexpr unsigned width=3440, height=1440;
const bool hdr=!getenv("FR_SDR");
const bool mismatch=getenv("FR_MISMATCH")!=nullptr;
const bool build17=getenv("FR_BUILD17")!=nullptr;
const bool build7=getenv("FR_BUILD7")!=nullptr;
const bool control=getenv("FR_CONTROL")!=nullptr;
const bool trace=getenv("FR_TRACE") && !std::strcmp(getenv("FR_TRACE"),"1");
const bool trace_fail=trace && getenv("FR_TRACE_FAIL") && !std::strcmp(getenv("FR_TRACE_FAIL"),"1");
// Every run checks the default Split, priority and large buffer requests on
// the first connection. FR_DEFAULTS=1 then keeps them without a single click.
// Otherwise the flags select the final receiver and an unset flag turns that
// option off through its button. Without FR_SPLIT the media runs Inline.
const bool defaults=getenv("FR_DEFAULTS") && !std::strcmp(getenv("FR_DEFAULTS"),"1");
const bool split=defaults || (getenv("FR_SPLIT") && !std::strcmp(getenv("FR_SPLIT"),"1"));
const bool fail_setup=getenv("FR_FAIL_SETUP") && !std::strcmp(getenv("FR_FAIL_SETUP"),"1");
const bool fail_runtime=getenv("FR_FAIL_RUNTIME") && !std::strcmp(getenv("FR_FAIL_RUNTIME"),"1");
const bool fallback=fail_setup || fail_runtime;
const bool raise_qos=defaults || (getenv("FR_QOS") && !std::strcmp(getenv("FR_QOS"),"1"));
const bool qos_stall=getenv("FR_QOS_STALL")!=nullptr;
const bool restore_fail=getenv("FR_QOS_RESTORE_FAIL")!=nullptr;
const bool apply_fail=getenv("FR_QOS_APPLY_FAIL")!=nullptr;
// All faults and FR_LARGE_REDUCED require a FR_TEST_FALLBACK=1 plugin build.
const bool large=defaults || (getenv("FR_LARGE_BUFFERS") && !std::strcmp(getenv("FR_LARGE_BUFFERS"),"1"));
const bool large_socket_fail=getenv("FR_LARGE_SOCKET_FAIL")!=nullptr;
const bool large_setup_fail=getenv("FR_LARGE_SETUP_FAIL")!=nullptr;
const bool large_stall=getenv("FR_LARGE_STALL")!=nullptr;
const bool large_reduced=getenv("FR_LARGE_REDUCED")!=nullptr;
const bool large_fault=large_socket_fail || large_setup_fail || large_stall;
const bool stall=fail_runtime || qos_stall || large_stall;
const bool ends_inline=!split || fallback || stall;
constexpr int requested_buffer=8*1024*1024;
int large_size=0;
// Mirror the primary source. Only connections that deliver media count.
bool connected=false;
unsigned reconnects=0;
std::vector<fr::Header> sent;
bool unread_supported{};
const bool v6=control && !build7 && !getenv("FR_BUILD9");
const bool v7=v6 && !build17 && !getenv("FR_BUILD18"); // Protocol 7 or later.
// AC-174..177. FR_CONTROL=1 alone keeps the complete protocol 7 regression.
const bool reconnect_test=getenv("FR_RECONNECT") && !std::strcmp(getenv("FR_RECONNECT"),"1");
const bool v8=v7 && reconnect_test;
const int wire_version=v8?8:v7?7:v6?6:5;
// The simulated Windows input. Every v8 report carries the current values.
enum InputState : uint32_t { Opening=0, Ready=1, Unavailable=2, Unsupported=3, InputError=4 };
uint32_t input_state=Ready, input_epoch=1;
const bool sdr_output=!hdr || mismatch;
const unsigned channels=getenv("FR_CHANNELS")?std::atoi(getenv("FR_CHANNELS")):8;
const bool wider=getenv("FR_OBS71")!=nullptr;
const unsigned outputs=wider?8:mismatch?2:(channels?channels:2);
const unsigned count=hdr?300:150;
constexpr unsigned levels[]={128,340,510,710};
std::array<std::atomic_bool,300> seen{};
std::atomic<int> good{}, bad{}, visible{};
std::atomic_bool device_logged{};
log_handler_t original_log;
void *log_context;
void check_log(int level,const char *format,va_list args,void *) {
    char text[4096]{};
    va_list copy;
    va_copy(copy,args);
    std::vsnprintf(text,sizeof text,format,copy);
    va_end(copy);
    if(std::strstr(text,"PrivateMonitor") || std::strstr(text,"PrivateSpeakers"))device_logged=true;
    original_log(level,format,args,log_context);
}
std::array<std::atomic_int,8> peaks{};
void video(void*, video_data *frame) {
    if (!frame->data[0]) return;
    auto luma=[&](unsigned x,unsigned y) -> int {
        auto line=frame->data[0]+y*frame->linesize[0];
        return sdr_output?line[x]*4:reinterpret_cast<uint16_t*>(line)[x]>>6;
    };
    if (luma(3000,0)<75) return;
    ++visible;
    if (mismatch) return; // libobs owns the tone map and downmix.
    for(int i=0;i<4;++i)
        if (std::abs(luma(430+i*860,0)-int(levels[i]))>(hdr?1:4)) { ++bad; return; }
    int step=hdr?2:4;
    int index=(luma(0,720)-128+step/2)/step;
    if (index>=0 && index<int(count) && !seen[index].exchange(true)) ++good;
}
void audio(void*,size_t,audio_data *frame) {
    for(unsigned i=0;i<outputs;i++){
        auto *ch=reinterpret_cast<float*>(frame->data[i]);
        if(ch) for(unsigned j=0;j<frame->frames;j++) {
            const int value=int(std::abs(ch[j])*10000);
            if(value>peaks[i].load())peaks[i]=value;
        }
    }
}
void write_all(int fd,const void *data,size_t bytes) {
    auto p=static_cast<const char*>(data);
    while(bytes){
        ssize_t n=send(fd,p,bytes,0);
        if(n<=0) {perror("send");std::exit(8);}
        bytes-=n;p+=n;
    }
}
std::vector<uint32_t> picture() {
    std::vector<uint32_t> frame(fr::stride(width)/4*height);
    for(unsigned row=0;row<height;row++){
        auto p=frame.data()+row*fr::stride(width)/4;
        for(unsigned x=0;x<width;x+=6){
            unsigned y=levels[x/860];
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
        }
    }
    return frame;
}
std::vector<float> tone(unsigned mix,bool silent) {
    std::vector<float> samples(800*mix);
    for(unsigned i=0;i<mix;i++)for(int j=0;j<800;j++)
        samples[j*mix+i]=silent ? 0 : .02*(i+1)*sin(2*M_PI*(120+60*i)*j/48000.);
    return samples;
}
// AC-176. One connection with a single clock and continuous sequences, where
// pictures and sound can stop separately and the input mix can change.
enum Parts : unsigned { Pictures=1, Sound=2, Both=3 };
struct Sender {
    int fd;
    uint64_t picture_tick=0, sound_tick=0;
    unsigned mix=8;
    bool recorded=true; // Only the primary source is traced.
    std::vector<uint32_t> frame=picture();
    void packet(const fr::Header &h,const void *data) {
        if(recorded && trace && !trace_fail)sent.push_back(h);
        write_all(fd,&h,sizeof h);
        write_all(fd,data,h.size);
    }
    void play(unsigned frames,unsigned parts=Both,bool silent=true) {
        const auto samples=tone(mix,silent);
        const auto profile=fr::profile(hdr,mix);
        const uint64_t start=os_gettime_ns();
        for(unsigned k=0;k<frames;++k) {
            const uint64_t stamp=start+uint64_t(k)*1000000000/60;
            os_sleepto_ns(stamp);
            if(parts & Pictures) {
                const auto mark=128+(hdr?2u:4u)*unsigned(picture_tick%count);
                frame[720*fr::stride(width)/4]=512|(mark<<10)|(512<<20);
                packet({fr::signature,fr::Video,fr::bytes(fr::Video,width,height),width,height,1,
                        stamp,picture_tick++,60,profile},frame.data());
            }
            if((parts & Sound) && mix)
                packet({fr::signature,fr::Audio,uint32_t(800*mix*sizeof(float)),0,0,800,
                        stamp,sound_tick++,0,profile},samples.data());
        }
    }
};
void inject(int fd, bool packed, unsigned frames, bool silent=false, obs_source_t *arm=nullptr,
            PropertyUpdates *updates=nullptr) {
    auto frame=picture();
    std::vector<uint8_t> compact(fr::bytes(fr::Packed,width,height));
    auto set=[](uint8_t *p,unsigned i,unsigned val){
        for(unsigned b=0;b<10;b++){
            unsigned bit=i*10+b;
            p[bit/8]=(p[bit/8]&~(1u<<(bit%8)))|(((val>>b)&1)<<(bit%8));
        }
    };
    if(packed){
        for(unsigned x=0;x<width;x++){
            auto *tile=compact.data()+(x/16)*60;
            for(unsigned offset : {0,20,40})
                set(tile+offset,x%16,offset==40?512:levels[x/860]);
        }
        size_t row=((width+15)/16)*60;
        for(unsigned j=1;j<height/2;j++) memcpy(compact.data()+row*j,compact.data(),row);
    }
    const auto tones=tone(channels,silent);
    const bool gap = getenv("FR_ERRORS") && !silent;
    uint64_t start=os_gettime_ns();
    for(unsigned k=0;k<frames;k++){
        uint64_t stamp=start+uint64_t(k)*1000000000/60;
        os_sleepto_ns(stamp);
        // Allow the first status/format and any explicit trace action to settle.
        if (updates && k==50) updates->reset();
        if (arm && k==12) {
            // Start within the continuous stream. A standalone warmup would
            // insert a timestamp discontinuity into the OBS output test.
            sent.clear();
            trace_click(arm,true);
        }
        frame[720*fr::stride(width)/4]=512|((128+(hdr?2:4)*k)<<10)|(512<<20);
        auto kind=packed?fr::Packed:fr::Video;
        if(packed) set(compact.data()+360*((width+15)/16)*60,0,128+(hdr?2:4)*k);
        fr::Header v{fr::signature,kind,fr::bytes(kind,width,height),width,height,1,stamp,k+(gap && k>=5 ? 2u : 0u),60,fr::profile(hdr,channels)};
        fr::Header a{fr::signature,fr::Audio,800*channels*4,0,0,800,stamp,k,0,v.profile};
        if(trace && !trace_fail) {
            sent.push_back(v);
            if(channels)sent.push_back(a);
        }
        write_all(fd,&v,sizeof v); write_all(fd,packed?compact.data():static_cast<void*>(frame.data()),v.size);
        if(channels){ write_all(fd,&a,sizeof a); write_all(fd,tones.data(),a.size); }
    }
}
}
// AC-011. Check the loaded module identity before and during reception,
// including the state where media is paused for a test.
static bool identity(obs_source_t *src) {
    auto *props=obs_source_properties(src);
    auto *item=obs_properties_get(props,"receiver_version");
    auto *expected=getenv("FR_EXPECT_VERSION");
    std::string text=item?obs_property_description(item):"";
    bool ok=item && obs_property_get_type(item)==OBS_PROPERTY_TEXT &&
        obs_property_text_type(item)==OBS_TEXT_INFO && expected && text==expected;
    std::printf("Receiver version: %s\n", text.c_str());
    obs_properties_destroy(props);
    return ok;
}
// AC-007. A throttled loopback source tests the actual wall clock, without
// saturating the developer machine or sending any private pixels.
static bool enabled(obs_properties_t *p,const char *name) {
    auto *item=obs_properties_get(p,name);
    return item && obs_property_enabled(item);
}
static bool switches_off(obs_properties_t *p) {
    return !enabled(p,"rx_switch") && !enabled(p,"rx_qos_switch") && !enabled(p,"rx_large_switch");
}
static std::string prop(obs_properties_t *,const char *);
// AC-175/177. Both buttons stay visible and explain why they are disabled.
constexpr const char *reconnect_keys[]={"reconnect_audio","reconnect_video"};
static bool reconnect_off(obs_properties_t *p) {
    for(auto key:reconnect_keys) {
        auto *item=obs_properties_get(p,key);
        if(!item || obs_property_get_type(item)!=OBS_PROPERTY_BUTTON || obs_property_enabled(item))return false;
    }
    return !prop(p,"reconnect_status").empty();
}
static bool controls_off(obs_properties_t *p) { return switches_off(p) && reconnect_off(p); }
static bool pressed(obs_source_t *src,obs_properties_t *p,const char *key) {
    return obs_property_button_clicked(obs_properties_get(p,key),src);
}
// A disabled or outdated button must be rejected by its handler as well.
static bool reconnect_rejected(obs_source_t *src,obs_properties_t *p) {
    return !pressed(src,p,"reconnect_audio") && !pressed(src,p,"reconnect_video");
}
static void collect(obs_properties_t *props,std::vector<std::string> &keys) {
    auto *item=obs_properties_first(props);
    while(item) {
        keys.emplace_back(obs_property_name(item));
        if(obs_property_get_type(item)==OBS_PROPERTY_GROUP)collect(obs_property_group_content(item),keys);
        if(!obs_property_next(&item))break;
    }
}
// AC-096/175. Reception, both buttons, Windows settings, connection and
// receiver options, then statistics, diagnostics and the speed test.
static void require_order(obs_properties_t *props) {
    struct Key { const char *name; bool always; };
    const std::vector<std::vector<Key>> groups{
        {{"status",true}},
        {{"reconnect_audio",true}},
        {{"reconnect_video",true}},
        {{"remote_edit",false},{"remote_refresh",false},{"remote_devices",false},{"remote_apply",false}},
        {{"local",true},{"sender",true},{"port",true},{"rx_switch",true},
         {"rx_qos_switch",false},{"rx_large_switch",false}},
        {{"stats_refresh",true},{"rx_start",false},{"rx_stop",false},{"rx_status",true},
         {"speed",true},{"speed_confirm",false}}};
    std::vector<std::string> keys;
    collect(props,keys);
    const auto position=[&](const char *name) {
        const auto found=std::find(keys.begin(),keys.end(),name);
        return found==keys.end() ? -1 : int(found-keys.begin());
    };
    int previous=-1;
    for(const auto &group:groups) {
        int last=previous;
        for(const auto &key:group) {
            const int at=position(key.name);
            if(at<0 && !key.always)continue;
            if(at<=previous)std::fprintf(stderr,"Property %s is missing or out of order\n",key.name);
            require(at>previous,"AC-096 property order");
            last=std::max(last,at);
        }
        previous=last;
    }
    const int result=position("reconnect_status");
    require(result>=0 && result<position("local"),"AC-175 reconnect status placement");
}
// AC-097. Repeated clicks on Prepare must not send a single byte.
static bool click(obs_source_t *src,int fd) {
    auto *p=obs_source_properties(src);
    auto *button=obs_properties_get(p,"speed");
    auto *confirm=obs_properties_get(p,"speed_confirm");
    pollfd pending{fd,POLLIN,0};
    bool ok=enabled(p,"speed") && confirm && !enabled(p,"speed_confirm") &&
        !obs_property_button_clicked(confirm,src) && obs_property_button_clicked(button,src) &&
        obs_property_button_clicked(button,src) && enabled(p,"speed_confirm") && !poll(&pending,1,20);
    if(ok && getenv("FR_SPEED_EXPIRE")) {
        // Keep media flowing across the five-second socket timeout so this
        // checks expiry on the same connection, independently of reconnect.
        const auto start=os_gettime_ns();
        for (unsigned i=1; i<=3; ++i) {
            os_sleepto_ns(start+3000000000ULL*i);
            inject(fd,getenv("FR_PACKED")!=nullptr,1,true);
        }
        os_sleepto_ns(start+10100000000ULL);
        ok=obs_property_button_clicked(confirm,src) && !enabled(p,"speed_confirm") &&
            std::string_view(obs_property_description(confirm)).starts_with("Confirmation expired") &&
            !poll(&pending,1,20) &&
            obs_property_button_clicked(button,src);
    }
    // Starting and then abandoning an edit invalidates even another open dialog.
    auto *other=obs_source_properties(src);
    auto *draft=obs_data_create();
    obs_data_set_string(draft,"local","127.");
    obs_property_modified(obs_properties_get(other,"local"),draft);
    obs_data_release(draft);
    obs_properties_destroy(other);
    ok=ok && !obs_property_button_clicked(confirm,src) && !poll(&pending,1,20) &&
        obs_property_button_clicked(button,src) && obs_property_button_clicked(confirm,src) &&
        !obs_property_button_clicked(confirm,src);
    obs_properties_destroy(p);
    return ok;
}
static bool benchmark(obs_source_t *src,int fd,bool cancel) {
    if(!identity(src) || !click(src,fd)) return false;
    char cmd{};
    if(recv(fd,&cmd,1,0)!=1 || cmd!='B')return false;
    fr::Header h{fr::signature,fr::Speed,0,0,0,0,0,0};
    write_all(fd,&h,sizeof h);
    std::array<char,12500> data{};
    uint64_t start=os_gettime_ns();
    PropertyUpdates updates(src);
    auto *progress=obs_source_properties(src);
    for(int i=0;i<18200;i++){
        os_sleepto_ns(start+i*10000000ULL);
        if(i==30) {
            auto *props=obs_source_properties(src);
            auto *rate=obs_properties_get(props,"media_stats");
            bool paused=rate && std::string(obs_property_description(rate))=="Media statistics unavailable";
            auto *mode=obs_properties_get(props,"capture_mode");
            paused &= mode && std::string(obs_property_description(mode)).ends_with("Unavailable");
            paused &= controls_off(props) && reconnect_rejected(src,props); // AC-047/177.
            if(raise_qos && !ends_inline && !apply_fail && !restore_fail) paused &= prop(props,"rx_qos").find("Waiting for media")!=std::string::npos;
            if(control) paused &= !enabled(props,"remote_apply") && !enabled(props,"remote_refresh");
            obs_properties_destroy(props);
            require(paused && identity(src),"paused speed test state");
            updates.reset();
        }
        if(i==140) {
            require(updates.value()==0,"AC-096 speed counter triggered a rebuild");
            require(obs_property_button_clicked(obs_properties_get(progress,"stats_refresh"),src) &&
                    prop(progress,"speed_result").starts_with("Running (") &&
                    prop(progress,"speed_result").find("Average")!=std::string::npos,
                    "AC-096 speed progress on demand");
        }
        if(cancel && i==150) {
            auto *editing=obs_source_properties(src);
            auto *draft=obs_source_get_settings(src);
            obs_data_set_string(draft,"local","127.");
            obs_property_modified(obs_properties_get(editing,"local"),draft);
            obs_data_release(draft);
            bool cancelled=enabled(editing,"speed") && !obs_properties_get(editing,"speed_confirm") &&
                obs_property_button_clicked(obs_properties_get(editing,"speed"),src);
            obs_properties_destroy(editing);
            require(cancelled,"cancel while editing");
        }
        if(send(fd,data.data(),data.size(),0)<=0)break;
    }
    obs_properties_destroy(progress);
    usleep(100000);
    auto *props=obs_source_properties(src);
    auto *result=obs_properties_get(props,"speed_result");
    std::string msg=result?obs_property_description(result):"missing";
    std::printf("Speed result: %s\n",msg.c_str());
    obs_properties_destroy(props);
    return cancel ? msg=="Incomplete. Test cancelled." : msg.starts_with("Complete (180/180 s)");
}
// AC-012/013/014. A downgrade requires a fresh socket after a zero-byte close.
static bool greeting(int fd,const char *expected) {
    char request[sizeof(fr::hello)-1];
    return recv(fd,request,sizeof request,MSG_WAITALL)==sizeof request &&
           !memcmp(request,expected,sizeof request);
}
static int handshake(int srv,const char *expected) {
    int fd=accept(srv,nullptr,nullptr);
    return fd>=0 && greeting(fd,expected) ? fd : -1;
}
static int downgrade(int srv,int fd,const char *expected) {
    if(fd<0)return -1;
    if(getenv("FR_RST")){
        linger reset{1,0};
        setsockopt(fd,SOL_SOCKET,SO_LINGER,&reset,sizeof reset);
    }
    close(fd);
    return handshake(srv,expected);
}
static int connect_client(int srv) {
    input_state=channels?Ready:Unavailable; // A new connection starts a new epoch.
    input_epoch=1;
    int fd=handshake(srv,fr::hello8);
    if(!v8)fd=downgrade(srv,fd,fr::hello7);
    if(!v7)fd=downgrade(srv,fd,fr::hello6);
    if(!v6)fd=downgrade(srv,fd,fr::hello5);
    if(!control)fd=downgrade(srv,fd,fr::hello4);
    if(fd<0)return -1;
    if(trace && !trace_fail) {
        int unread{};
        unread_supported=ioctl(fd,FIONREAD,&unread)==0;
    }
    if(getenv("FR_LEGACY"))return downgrade(srv,fd,fr::hello);
    auto id=v8 ? fr::identity("0.1.39","45") : v7 ? fr::identity("0.1.31","37") : v6 ? (build17 ? fr::identity("0.1.12","17") : fr::identity("0.1.13","18")) : control ? (build7 ? fr::identity("0.1.2","7") : fr::identity("0.1.4","9")) : fr::identity("0.1.1","5");
    write_all(fd,id.data(),5);
    usleep(10000);
    write_all(fd,id.data()+5,id.size()-5);
    return fd;
}
static std::string prop(obs_properties_t *props,const char *name) {
    auto *item=obs_properties_get(props,name);
    return item ? obs_property_description(item) : "";
}

// AC-014..017. Drive the actual deferred OBS properties and inspect every
// outbound request. Neither the preview nor a stale click may cause a write.
static void require(bool ok,const char *what) {
    if(!ok) {
        std::fprintf(stderr,"Loopback test failed: %s\n",what);
        std::exit(21);
    }
}
static void expect_label(obs_source_t *src,const char *key,const char *expected) {
    for(int i=0;i<100;i++) {
        auto *props=obs_source_properties(src);
        bool found=prop(props,key).find(expected)!=std::string::npos;
        if (i==99 && !found) std::fprintf(stderr,"Expected %s in %s, got %s\n",expected,key,prop(props,key).c_str());
        obs_properties_destroy(props);
        if(found)return;
        usleep(10000);
    }
    require(false,key);
}

// AC-047/051. Use the actual source button and require a fresh protocol
// negotiation without sending a Windows setting change on the old socket.
static void expect_disconnect(int fd,int timeout) {
    pollfd disconnected{fd,POLLIN,0};
    char unexpected{};
    require(poll(&disconnected,1,timeout)>0,"receiver did not disconnect");
    const auto received=recv(fd,&unexpected,1,0);
    require(received==0 || (received<0 && errno==ECONNRESET),
            "unexpected control request while disconnecting");
    close(fd);
}

constexpr const char *split_mode="Requested Split · Active Split";
constexpr const char *inline_mode="Requested Inline · Active Inline";
constexpr const char *normal_priority="Receiver priority · Normal";
constexpr const char *normal_buffers="Large buffers · Normal";
constexpr const char *raised="User Initiated request confirmed";

static void probe_receive_buffer() {
    const int wanted=large_reduced?requested_buffer/2:requested_buffer;
    int probe=socket(AF_INET,SOCK_STREAM,0);
    socklen_t length=sizeof large_size;
    require(probe>=0 && !setsockopt(probe,SOL_SOCKET,SO_RCVBUF,&wanted,sizeof wanted) &&
            !getsockopt(probe,SOL_SOCKET,SO_RCVBUF,&large_size,&length),
            "this Mac rejects an 8 MiB SO_RCVBUF (see kern.ipc.maxsockbuf)");
    close(probe);
}

// A new or recreated source shows its requests before it ever connects.
static void expect_pending_defaults(obs_source_t *src) {
    expect_label(src,"rx_mode","Requested Split · Active —");
    expect_label(src,"rx_qos","Raise requested · Waiting for media");
    expect_label(src,"rx_large","Requested · Queue pending · Receive buffer pending, 8388608 bytes requested");
    auto *p=obs_source_properties(src);
    require(controls_off(p) && reconnect_rejected(src,p),"receiver controls enabled without a connection");
    obs_properties_destroy(p);
}

// The socket size is reported apart from the queue and may be reduced.
static void expect_large_active(obs_source_t *src) {
    expect_label(src,"rx_large","Requested · Queue active");
    auto *p=obs_source_properties(src);
    const auto text=prop(p,"rx_large");
    obs_properties_destroy(p);
    constexpr std::string_view key="Actual receive buffer ";
    const auto pos=text.find(key);
    require(pos!=std::string::npos,"missing receive buffer size");
    const int actual=std::atoi(text.c_str()+pos+key.size());
    require(actual>=large_size,"effective receive buffer size");
    require((text.find("reduced from 8388608 requested")!=std::string::npos)==(actual<requested_buffer),
            "reduced receive buffer status");
    require(!large_reduced || actual<requested_buffer,"FR_LARGE_REDUCED needs FR_TEST_FALLBACK=1");
    std::printf("%s\n",text.c_str());
}

static void expect_inline(obs_source_t *src) {
    auto *p=obs_source_properties(src);
    require(!obs_properties_get(p,"rx_qos_switch") && !obs_properties_get(p,"rx_large_switch"),
            "Split options leaked to Inline");
    require(prop(p,"rx_switch").find("raised priority and large buffers")!=std::string::npos,
            "Split button does not name its requests");
    obs_properties_destroy(p);
}

// Accept the next connection and require media in the expected mode.
static int resume(obs_source_t *src,int srv,bool packed,const char *mode,unsigned frames=3) {
    int fd=connect_client(srv);
    require(fd>=0,"receiver did not connect");
    if(connected)++reconnects;
    connected=true;
    inject(fd,packed,frames,true);
    expect_label(src,"status","Receiving");
    expect_label(src,"rx_mode",mode);
    return fd;
}

// A simulated setup failure closes the connection before taking any media.
static void expect_setup_failure(int srv) {
    int fd=connect_client(srv);
    require(fd>=0,"connection before setup failure");
    expect_disconnect(fd,2500);
}

static void click_switch(obs_source_t *src,int fd,const char *key) {
    auto *p=obs_source_properties(src);
    auto *button=obs_properties_get(p,key);
    const auto warning=prop(p,"rx_warning");
    for(const char *word:{"reconnect","recording","gap","not saved"})
        require(warning.find(word)!=std::string::npos,"incomplete receiver warning");
    require(enabled(p,key) && obs_property_get_type(button)==OBS_PROPERTY_BUTTON &&
            obs_property_button_clicked(button,src),key);
    require(!obs_property_button_clicked(button,src),"stale receiver switch accepted");
    obs_properties_destroy(p);
    expect_disconnect(fd,1500);
}

// Follow a request for all three options, either from a new source or from
// the Split button, through any simulated fault to its fallback.
static int start_split(obs_source_t *src,int srv,bool packed) {
    if(fail_setup) {
        // AC-049. Large buffers fail first, then normal Split, then Inline runs.
        expect_setup_failure(srv);
        expect_label(src,"rx_large","reverted to normal");
        expect_setup_failure(srv);
        expect_label(src,"rx_mode","Split setup failed");
        int fd=resume(src,srv,packed,inline_mode);
        expect_inline(src);
        return fd;
    }
    if(large_setup_fail)expect_setup_failure(srv);
    int fd=resume(src,srv,packed,split_mode,stall?1:3);
    expect_label(src,"rx_qos",apply_fail?"Request rejected":raised);
    if(large_socket_fail || large_setup_fail) {
        expect_label(src,"rx_large",large_socket_fail?"Simulated receive buffer failure":"Media buffer unavailable");
        expect_label(src,"rx_large","reverted to normal");
        return fd;
    }
    expect_large_active(src);
    if(stall) {
        // AC-049/066. A stalled delivery clears every request, including a
        // previously confirmed boost.
        expect_disconnect(fd,3000);
        expect_label(src,"rx_mode","Split stopped");
        fd=resume(src,srv,packed,inline_mode);
        expect_inline(src);
    }
    return fd;
}

// The very first connection must already use all three options. A fallback
// survives an ordinary reconnect and only an explicit click tries again.
static int exercise_defaults(obs_source_t *src,int srv,bool packed) {
    int fd=start_split(src,srv,packed);
    if(fallback || stall || large_fault) {
        const bool to_inline=fallback || stall;
        close(fd);
        fd=resume(src,srv,packed,to_inline?inline_mode:split_mode);
        if(to_inline)expect_inline(src);
        else expect_label(src,"rx_large","reverted to normal");
        click_switch(src,fd,to_inline?"rx_switch":"rx_large_switch");
        return start_split(src,srv,packed);
    }
    if(restore_fail) {
        // AC-066. The reader is retired, no response is sent under elevated QoS.
        close(fd);
        fd=resume(src,srv,packed,split_mode);
        expect_label(src,"rx_qos","Restore failed");
        expect_label(src,"diagnostics","retired after QoS restore failure: 1");
        expect_large_active(src);
    }
    return fd;
}

// Reach the receiver selected by the environment through the source buttons.
// Each option must keep its own state while the other one changes.
static int select_receiver(obs_source_t *src,int srv,int fd,bool packed) {
    if(defaults || fallback || stall)return fd;
    const bool qos_fault=apply_fail || restore_fail;
    if(!split || (!large_fault && !qos_fault)) {
        click_switch(src,fd,"rx_switch");
        fd=resume(src,srv,packed,inline_mode);
        expect_inline(src);
        if(!split)return fd;
        click_switch(src,fd,"rx_switch");
        fd=start_split(src,srv,packed); // Requests all three again.
    }
    auto toggle=[&](const char *key) {
        click_switch(src,fd,key);
        fd=resume(src,srv,packed,split_mode);
    };
    // AC-065. Never save priority in settings.
    if(!qos_fault) {
        toggle("rx_qos_switch");
        expect_label(src,"rx_qos",normal_priority);
        if(large_fault)expect_label(src,"rx_large","reverted to normal");
        else expect_large_active(src);
        if(raise_qos) {
            toggle("rx_qos_switch");
            expect_label(src,"rx_qos",raised);
        }
    }
    if(!large_fault) {
        const char *priority=apply_fail?"Request rejected":restore_fail?"Restore failed":
                             raise_qos?raised:normal_priority;
        toggle("rx_large_switch");
        expect_label(src,"rx_large",normal_buffers);
        expect_label(src,"rx_qos",priority);
        if(large) {
            toggle("rx_large_switch");
            expect_large_active(src);
            expect_label(src,"rx_qos",priority);
        }
    }
    return fd;
}

// AC-051. Invalid address pairs must stay disconnected even with a visible,
// active source. All actual connection attempts in this fixture are loopback.
static void reject_bad_endpoints(int srv) {
    for(const char *sender:{"127.","127.0.0.2","192.0.2.1"}) {
        auto *settings=obs_data_create();
        obs_data_set_string(settings,"local","127.0.0.1");
        obs_data_set_string(settings,"sender",sender);
        auto *src=obs_source_create("framerelay","Invalid endpoints",settings,nullptr);
        obs_data_release(settings);
        require(src,"create invalid endpoint fixture");
        obs_source_inc_showing(src);
        obs_source_inc_active(src);
        expect_label(src,"status","Enter the two private IPv4 addresses");
        auto *props=obs_source_properties(src);
        require(controls_off(props) && reconnect_rejected(src,props) && !enabled(props,"speed"),
                "invalid endpoint controls");
        obs_properties_destroy(props);
        pollfd waiting{srv,POLLIN,0};
        require(poll(&waiting,1,150)==0,"invalid endpoints connected to the loopback peer");
        obs_source_dec_active(src);
        obs_source_dec_showing(src);
        obs_source_release(src);
    }
}

namespace fs=std::filesystem;
static fs::path trace_directory(const char *module) {
    auto *root=getenv("FR_LOOPBACK_HOME");
    if(!root && !trace)return {};
    // A direct invocation must never arm the recorder in an ordinary HOME.
    auto output=fs::canonical(module).parent_path().parent_path().parent_path().parent_path();
    require(root && getenv("HOME") && !std::strcmp(root,getenv("HOME")) &&
            fs::path(root).filename().string().starts_with("loopback-home.") &&
            fs::canonical(root).parent_path()==output &&
            fs::canonical(fs::path(root)/"Library/Logs")==fs::path(root)/"Library/Logs",
            "use obs-loopback.sh to create an isolated trace home");
    auto dir=fs::path(root)/"Library/Logs/FrameRelay";
    require(trace_fail ? fs::is_regular_file(fs::symlink_status(dir)) :
                         !fs::exists(fs::symlink_status(dir)), "unexpected trace destination");
    return dir;
}
static void trace_click(obs_source_t *src,bool start) {
    auto *props=obs_source_properties(src);
    auto *status=obs_properties_get(props,"rx_status");
    require(status && obs_property_get_type(status)==OBS_PROPERTY_TEXT &&
            obs_property_text_type(status)==OBS_TEXT_INFO,"trace status property");
    const char *key=start?"rx_start":"rx_stop";
    auto *button=obs_properties_get(props,key);
    require_order(props);
    auto *next=button;
    require(button && obs_property_next(&next) && next==status,"AC-096 diagnostics state beside its button");
    require(obs_property_get_type(button)==OBS_PROPERTY_BUTTON && enabled(props,key) &&
            !enabled(props,start?"rx_stop":"rx_start"),"trace button interlock");
    require(obs_property_button_clicked(button,src),"trace button rejected");
    obs_properties_destroy(props);
    expect_label(src,"rx_status",trace_fail?"Failed":start?"Recording":"Saved");
    if(start && !trace_fail) {
        auto *recording=obs_source_properties(src);
        require(switches_off(recording),"mode switch enabled during trace");
        obs_properties_destroy(recording);
    }
}
static std::vector<std::string_view> columns(std::string_view line) {
    std::vector<std::string_view> result;
    for(;;) {
        auto pos=line.find('\t');
        result.push_back(line.substr(0,pos));
        if(pos==line.npos)return result;
        line.remove_prefix(pos+1);
    }
}
static void verify_trace(const fs::path &dir,bool reconnect) {
    if(dir.empty())return;
    if(trace_fail) {
        require(fs::is_regular_file(dir) && !fs::file_size(dir),"failure fixture changed");
        return;
    }
    if(!trace) {
        require(!fs::exists(dir) || (fs::is_directory(dir) && fs::is_empty(dir)),
                "trace written without opt-in");
        return;
    }
    fs::path file;
    for(auto &entry:fs::directory_iterator(dir)) {
        auto name=entry.path().filename().string();
        auto status=entry.symlink_status();
        require(file.empty() && name.starts_with("receiver-") && name.ends_with(".packets.tsv") &&
                fs::is_regular_file(status) && (status.permissions() & fs::perms::mask)==
                    (fs::perms::owner_read | fs::perms::owner_write),
                "expected one private receiver trace");
        file=entry.path();
    }
    std::ifstream input(file);
    std::string header,line;
    require(std::getline(input,header) && header.starts_with(
            "stream\tordinal\tmedia_end\tkind\tsequence\ttimestamp\tbody_bytes\tstart_ns\theader_ns\tbody_ns"
            "\theader_calls\tbody_calls\theader_partial\tbody_partial\t") &&
            header.find("\tlost_before\t")!=std::string::npos && header.ends_with(
            "\tbody_cpu_ns\tbody_detail\tbody_max_cpu_ns\tbody_max_unread_before_bytes"
            "\tbody_max_unread_after_bytes\ttrace_session\treceiver_pid\treceiver_tid"
            "\tbody_max_start_ns\tbody_max_end_ns\tqos_requested\tqos_state"
            "\tlarge_buffers\tqueued_video\tqueued_audio_frames\tqueued_bytes"
            "\thigh_video\thigh_audio_frames\thigh_bytes"
            "\tsaturated_packets\tsaturated_wait_ns\tdrain_waits\tdrain_wait_ns"),"trace schema");
    const auto names=columns(header);
    const auto column=[&](std::string_view name) {
        const auto pos=std::find(names.begin(),names.end(),name);
        require(pos!=names.end(),"missing trace column");
        return size_t(pos-names.begin());
    };
    const size_t obs_start=column("obs_start_ns"),obs_time=column("obs_ns");
    const size_t body_end=column("body_end_ns"),read_gap=column("read_gap_ns"),post_obs=column("post_obs_ns");
    const size_t split_col=column("split"),delivered=column("delivered");
    const size_t queue_wait=column("queue_wait_ns"),queue_depth=column("queue_depth");
    const size_t lost=column("lost_before"),longest_return=column("body_max_return_bytes");
    const size_t longest_wall=column("body_max_ns"),body_cpu=column("body_cpu_ns");
    const size_t detail=column("body_detail"),longest_cpu=column("body_max_cpu_ns");
    const size_t unread_before=column("body_max_unread_before_bytes");
    const size_t unread_after=column("body_max_unread_after_bytes");
    // AC-061. Receiver IDs remain attached to the packet across Split delivery.
    const size_t session_col=column("trace_session"),pid_col=column("receiver_pid"),tid_col=column("receiver_tid");
    const size_t max_start=column("body_max_start_ns"),max_end=column("body_max_end_ns");
    const size_t body_start=column("body_start_ns");
    const size_t requested=column("qos_requested"),state=column("qos_state");
    const size_t large_col=column("large_buffers"),rcvbuf=column("rcvbuf_bytes");
    const size_t first_buffer=column("queued_video"); // Ten adjacent columns.
    const bool large_active=large && !large_fault;
    size_t size_samples=0;
    std::array<uint64_t,10> buffers{};
    uint64_t session_id=0, receiver_tid=0;
    timespec cpu_clock{};
    const bool cpu_supported=clock_gettime(CLOCK_THREAD_CPUTIME_ID,&cpu_clock)==0;
    size_t next=0,rows=0,streams=0,overlaps=0,video_rows=0,detailed_rows=0,slow_unsampled=0;
    uint64_t stream=0,ordinal=0,end=0,obs_total=0;
    while(std::getline(input,line) && line!="#end\t0") {
        auto fields=columns(line);
        require(fields.size()==names.size(),"trace field count");
        auto value=[&](size_t i) {
            uint64_t n{};
            auto field=fields.at(i);
            auto stop=field.data()+field.size();
            auto [p,ec]=std::from_chars(field.data(),stop,n);
            require(ec==std::errc{} && p==stop,"non-numeric trace field");
            return n;
        };
        for(size_t i=0;i<fields.size();++i) {
            auto field=fields[i];
            if(i==longest_return && field.starts_with('-') && field.size()>1)field.remove_prefix(1);
            require(field.find_first_not_of("0123456789")==field.npos,"unexpected trace content");
        }
        require(value(7) && value(8)>0 && value(9)>0 && value(10)>value(12) && value(11)>value(13) &&
                !value(lost),"trace receive calls or packet loss");
        // AC-048/050. A later read may start before OBS returns in B.
        require(value(split_col)==split && value(delivered)==1,"trace receive mode or delivery");
        require(value(requested)==raise_qos &&
                value(state)==(restore_fail?6:apply_fail?4:raise_qos?1:0),"unexpected QoS state");
        require(value(large_col)==large_active,"unexpected large buffer state");
        if(large_active && !fields[rcvbuf].empty()) {
            require(value(rcvbuf)>=uint64_t(large_size),"traced receive buffer size");
            ++size_samples;
        }
        if(split) {
            value(queue_wait);
            const auto previous=buffers;
            for(size_t i=0;i<buffers.size();++i)buffers[i]=value(first_buffer+i);
            require(buffers[0]<=(large_active?36u:1u) && buffers[0]<=value(queue_depth) &&
                    buffers[2]>=value(6),"split queue occupancy");
            for(size_t i=0;i<3;++i)require(buffers[i]<=buffers[i+3],"occupancy above its high-water mark");
            if(rows && stream==value(0))for(size_t i=3;i<buffers.size();++i)
                require(buffers[i]>=previous[i],"cumulative buffer measurement decreased");
        } else {
            for(size_t i=0;i<buffers.size();++i)
                require(fields[first_buffer+i].empty(),"inline buffer measurements");
            require(fields[queue_wait].empty() && fields[queue_depth].empty(),"inline queue measurements");
        }
        obs_total+=value(obs_time);
        if(fields[read_gap].empty()) {
            require(fields[post_obs].empty(),"post-OBS gap without next read");
        } else {
            const auto read_start=value(body_end)+value(read_gap);
            const auto obs_end=value(obs_start)+value(obs_time);
            if(read_start<obs_end) {
                require(split && fields[post_obs].empty(),"overlap reported as a post-OBS gap");
                ++overlaps;
            } else {
                require(value(post_obs)==read_start-obs_end,"incorrect post-OBS gap");
            }
        }
        // Recording can begin while the next header read is already waiting.
        if(!rows && !sent.empty() && (sent.front().timestamp!=value(5) || sent.front().type!=value(3)))++next;
        require(next<sent.size(),"unexpected trace packet");
        const auto &h=sent[next++];
        require(value(3)==h.type && value(4)==h.sequence && value(5)==h.timestamp &&
                value(6)==h.size,"wire header mismatch");
        if(!rows)session_id=value(session_col);
        if(!rows || value(0)!=stream)receiver_tid=value(tid_col);
        require(session_id && session_id==value(session_col) && value(pid_col)==uint64_t(getpid()) &&
                receiver_tid && receiver_tid==value(tid_col),"unexpected receiver identity");
        if(h.type==fr::Audio)
            require(fields[max_start].empty() && fields[max_end].empty(),"audio call timestamps");
        else
            require(value(body_start)<=value(max_start) && value(max_start)<=value(max_end) &&
                    value(max_end)<=value(body_end) && value(max_end)-value(max_start)==value(longest_wall),
                    "longest call outside video body or wrong duration");
        // AC-054/056. New probes apply only to video bodies. Whole-body
        // CPU and the longest-call CPU refer to different intervals.
        if(h.type==fr::Audio) {
            require(fields[body_cpu].empty() && fields[detail].empty() && fields[longest_cpu].empty() &&
                    fields[unread_before].empty() && fields[unread_after].empty(),"video probes on audio");
        } else {
            ++video_rows;
            const auto selected=value(detail);
            require(selected<=1,"invalid detail selection flag");
            require(!cpu_supported || !fields[body_cpu].empty(),"missing video body CPU");
            if(selected) {
                ++detailed_rows;
                require(!cpu_supported || (!fields[longest_cpu].empty() && value(longest_cpu)<=value(body_cpu)),
                        "invalid longest call CPU");
                require(!unread_supported || (!fields[unread_before].empty() && !fields[unread_after].empty()),
                        "missing selected longest call socket readings");
            } else {
                require(fields[longest_cpu].empty() && fields[unread_before].empty(),
                        "detailed probes on unselected video");
                const bool slow=value(longest_wall)>=4'000'000;
                slow_unsampled+=slow;
                require(slow ? (!unread_supported || !fields[unread_after].empty()) : fields[unread_after].empty(),
                        "unselected video post-call socket reading and threshold disagree");
            }
        }
        if(!rows || stream!=value(0)) {
            require(value(0)>stream,"stream reused");
            stream=value(0);
            ordinal=end=0;
            ++streams;
        }
        end+=sizeof(fr::Header)+h.size;
        require(value(1)==++ordinal && value(2)==end,"trace media cursor");
        ++rows;
    }
    require(line=="#end\t0" && input.peek()==EOF && next==sent.size() &&
            obs_total && (!reconnect || streams>1) && (!split || overlaps),
            "incomplete trace, OBS timings, overlap or reconnect");
    require(!large_active || size_samples,"missing receive buffer samples");
    if(split)std::printf("Split high-water: %llu video, %llu audio frames, %llu bytes\n",
        static_cast<unsigned long long>(buffers[3]),static_cast<unsigned long long>(buffers[4]),
        static_cast<unsigned long long>(buffers[5]));
    require(detailed_rows && detailed_rows<video_rows,"missing selected or unselected video rows");
    std::printf("Receiver trace: %zu packets, %zu streams, %zu overlapping reads\n",rows,streams,overlaps);
    std::printf("Video body probes: %zu/%zu selected, %zu unselected slow calls\n",
                detailed_rows,video_rows,slow_unsampled);
}
static void report(int fd,fr::Report r) {
    if (v6 && !r.capture) r.capture=2;
    if (v8) {
        r.audio_state=input_state;
        r.audio_epoch=input_epoch;
    }
    auto header=fr::control_header(wire_version);
    write_all(fd,&header,sizeof header);
    write_all(fd,&r,header.size);
}
static void expect_request(int fd,fr::Request expected) {
    if(v6 && expected.op=='A' && !expected.capture)expected.capture=2;
    fr::Request q{};
    const auto size=fr::request_size(wire_version);
    pollfd pending{fd,POLLIN,0};
    require(poll(&pending,1,1500)>0 && recv(fd,&q,size,MSG_WAITALL)==ssize_t(size) &&
            !memcmp(&q,&expected,sizeof q),"unexpected or missing control request");
}
static void apply(obs_source_t *src,unsigned mbps,unsigned fps,const char *preview,bool fits=true,
                  obs_properties_t *props=nullptr,bool capture=true) {
    if (!props) props=obs_source_properties(src);
    require(!enabled(props,"remote_apply") && enabled(props,"remote_edit"),"initial editor state");
    require(obs_property_button_clicked(obs_properties_get(props,"remote_edit"),src),"begin edit");
    require(!enabled(props,"speed") && !enabled(props,"remote_refresh"),"protect rate edits");
    require(controls_off(props) && reconnect_rejected(src,props),"receiver controls enabled during remote edit");
    auto *draft=obs_data_create();
    obs_data_set_string(draft,"local","127.0.0.1");
    obs_data_set_string(draft,"sender","127.0.0.1");
    obs_data_set_int(draft,"remote_mbps",mbps);
    obs_data_set_int(draft,"remote_fps",fps);
    if (v6) obs_data_set_bool(draft,"remote_capture",capture);
    obs_properties_apply_settings(props,draft);
    obs_data_release(draft);
    // AC-096. Refresh keeps draft values and the original session/revision.
    require(obs_property_button_clicked(obs_properties_get(props,"stats_refresh"),src) &&
            !enabled(props,"speed") && !enabled(props,"remote_refresh"),"refresh during remote draft");
    require(prop(props,"remote_preview").find(preview)!=std::string::npos,"format preview");
    require(enabled(props,"remote_apply")==fits,"apply availability");
    obs_property_button_clicked(obs_properties_get(props,"remote_apply"),src);
    if(fits) {
        // Try even the button from before the request became pending.
        obs_property_button_clicked(obs_properties_get(props,"speed"),src);
        auto *pending=obs_source_properties(src);
        require(!enabled(pending,"speed") && !enabled(pending,"remote_apply"),"pending interlock");
        require(controls_off(pending) && reconnect_rejected(src,pending),
                "receiver controls enabled during a pending remote write");
        obs_properties_destroy(pending);
    }
    obs_properties_destroy(props);
}
// AC-130..135. Change one system cursor flag at a time. Windows reports
// stored preferences separately from the current capture's ability to use them.
static void exercise_cursors(obs_source_t *src,int fd) {
    auto live=fr::Report{fr::Snapshot,0,28,6469,60,width,height,{},{},2,fr::AppFrames};
    auto update=[&](uint32_t status,const char *expected) {
        live.cursor_status=status;
        report(fd,live);
        expect_label(src,"cursor_status",expected);
        expect_label(src,"status","Receiving");
    };
    update(fr::CursorUnsupported,"WGC) · Unsupported");
    update(fr::CursorFailed,"WGC) · Could not apply");
    update(fr::CursorApplied,"WGC) · Off (applied)");
    auto change=[&](unsigned id,const char *key,bool selected,unsigned mask,const char *summary,bool reject=false) {
        auto *props=obs_source_properties(src);
        require(obs_property_button_clicked(obs_properties_get(props,"remote_edit"),src),"begin cursor edit");
        auto *draft=obs_source_get_settings(src);
        obs_data_set_bool(draft,key,selected);
        obs_property_modified(obs_properties_get(props,key),draft);
        obs_data_release(draft);
        require(obs_property_button_clicked(obs_properties_get(props,"remote_apply"),src),"save cursor draft");
        obs_properties_destroy(props);
        expect_request(fd,{'A',id,live.revision,6469,60,2,mask});
        if(!reject) {
            ++live.revision;
            live.cursors=mask;
            live.cursor_status=fr::CursorUnknown;
        }
        auto ack=live;
        ack.id=id;
        ack.result=reject ? fr::Rejected : fr::Saved;
        report(fd,ack);
        expect_label(src,"remote_result",reject ? "Rejected" : "Check the system cursor status");
        expect_label(src,"cursor_saved",summary);
        expect_label(src,"status","Receiving");
    };
    change(8,"remote_cursor_dxgi",true,1,"DXGI On · WGC Off");
    expect_label(src,"cursor_status","Waiting for confirmation");
    update(fr::CursorApplied,"WGC) · Off (applied)");
    live.active=fr::DesktopFrames;
    update(fr::CursorApplied,"DXGI) · On (applied)");
    change(9,"remote_cursor_wgc",true,3,"DXGI On · WGC On");
    change(10,"remote_cursor_dxgi",false,2,"DXGI Off · WGC On");
    update(fr::CursorApplied,"DXGI) · Off (applied)");
    live.active=fr::AppFrames;
    update(fr::CursorApplied,"WGC) · On (applied)");
    change(11,"remote_cursor_wgc",false,0,"DXGI Off · WGC On",true);
    auto *saved=obs_source_get_settings(src);
    require(!obs_data_get_bool(saved,"remote_cursor_dxgi") && obs_data_get_bool(saved,"remote_cursor_wgc"),
            "rejected save must restore Windows preferences");
    obs_data_release(saved);
}

static fr::Report restored() {
    return {fr::Snapshot,0,v7?32u:v6?29u:27u,9000,60,width,height,{},{},0,0,v7?2u:0u};
}
static void restored_report(int fd) { report(fd,restored()); }
static int exercise_control(obs_source_t *src,int srv,int fd) {
    fr::Report r{fr::Snapshot,0,23,4000,120,width,height,{},{}};
    report(fd,r);
    constexpr char reason[]="Configured media budget too low";
    fr::Header blocked{fr::signature,fr::Blocked,sizeof(reason)-1,0,0,0,0,0};
    write_all(fd,&blocked,sizeof blocked);
    write_all(fd,reason,sizeof(reason)-1);
    expect_label(src,"status","Media blocked");
    expect_label(src,"remote_rates","4000 Mbps · 120 fps");
    std::strcpy(r.display,"PrivateMonitor / 3440 × 1440 / 240 Hz / HDR");
    std::strcpy(r.playback,"PrivateSpeakers / 7.1 / 48000 Hz / 32-bit float");
    report(fd,r); // Asynchronous device data need not wait for media.
    expect_label(src,"remote_devices","PrivateMonitor");
    expect_label(src,"remote_devices","PrivateSpeakers");
    auto *settings=obs_source_get_settings(src);
    if(v6) require(obs_data_get_bool(settings,"remote_capture"),"saved app capture not loaded");
    else expect_label(src,"capture_mode","Unavailable");
    require(!std::strstr(obs_data_get_json(settings),"Private"),"device metadata in OBS settings");
    require(obs_data_get_int(settings,"remote_mbps")==4000 && obs_data_get_int(settings,"remote_fps")==120,
            "prefill from Windows");
    obs_data_release(settings);
    auto *props=obs_source_properties(src);
    require(enabled(props,"remote_refresh"),"refresh while blocked");
    obs_property_button_clicked(obs_properties_get(props,"remote_refresh"),src);
    obs_properties_destroy(props);
    expect_request(fd,{'R',1,0,0,0});
    r.id=1;
    std::strcpy(r.display,"PrivateMonitor updated");
    report(fd,r);
    expect_label(src,"remote_devices","PrivateMonitor updated");
    auto *cancel=obs_source_properties(src);
    auto *capture=obs_properties_get(cancel,"remote_capture");
    auto *edit=obs_properties_get(cancel,"remote_edit");
    require(obs_property_button_clicked(edit,src),"begin draft");
    require(bool(capture && obs_property_visible(capture))==v6,"capture option negotiation");
    for(auto key:{"remote_cursor_dxgi","remote_cursor_wgc","remote_cursor_warning"}) {
        auto *field=obs_properties_get(cancel,key);
        require(v7 ? field && obs_property_visible(field) : !field,"cursor option negotiation");
    }
    if(v7) {
        auto text=prop(cancel,"remote_cursor_warning");
        for (auto word:{"recordings","live streams","game"})
            require(text.find(word)!=std::string::npos,"cursor inclusion warning");
        auto *draft=obs_source_get_settings(src);
        obs_data_set_bool(draft,"remote_cursor_dxgi",true);
        obs_property_modified(obs_properties_get(cancel,"remote_cursor_dxgi"),draft);
        obs_data_release(draft);
        pollfd pending{fd,POLLIN,0};
        require(!poll(&pending,1,50),"draft cursor preference sent without save");
    }
    require(obs_property_button_clicked(edit,src),"discard draft");
    obs_properties_destroy(cancel);
    if(v7) {
        expect_label(src,"cursor_saved","DXGI Off · WGC Off");
        auto *restored=obs_source_get_settings(src);
        require(!obs_data_get_bool(restored,"remote_cursor_dxgi"),"discarded cursor draft persisted");
        obs_data_release(restored);
    }
    apply(src,4000,60,"Does not fit",false);
    apply(src,5000,60,"4:2:0");
    expect_request(fd,{'A',2,23,5000,60});
    // Simulate a concurrent change on Windows. The stale revision loses.
    r.result=fr::Rejected; r.id=2; r.revision=24; r.mbps=4100;
    report(fd,r);
    expect_label(src,"remote_result","Rejected");
    expect_label(src,"remote_rates","4100 Mbps · 120 fps");
    apply(src,8000,60,"4:2:2");
    expect_request(fd,{'A',3,24,8000,60});
    r.result=fr::Saved; r.id=3; r.revision=25; r.mbps=8000; r.fps=60;
    report(fd,r);
    expect_label(src,"remote_result","Saved");
    expect_label(src,"status","Waiting for media");
    expect_label(src,"media_stats","Media statistics unavailable");
    inject(fd,false,8,true);
    expect_label(src,"status","Receiving");
    // AC-023. A failed window capture clears video, leaves the connection
    // usable and can resume the very same format without another handshake.
    if (!build7) {
        // AC-028. The released #10 receiver should show the sender's diagnostic.
        constexpr char pause[]="App capture paused - open - Creating the window capture item failed (HRESULT 0x80070005). Retrying.";
        blocked.size=sizeof(pause)-1;
        write_all(fd,&blocked,sizeof blocked);
        write_all(fd,pause,sizeof(pause)-1);
        expect_label(src,"status",pause);
        inject(fd,false,8,true);
        expect_label(src,"status","Receiving");
    }
    expect_label(src,"remote_rates","8000 Mbps · 60 fps");
    apply(src,8000,60,"4:2:2");
    expect_request(fd,{'A',4,25,8000,60});
    r.id=4; // A no-op acknowledges the same revision.
    report(fd,r);
    expect_label(src,"remote_result","Settings unchanged");
    expect_label(src,"status","Receiving");
    // AC-018. Same-format changes restart only on the previous sender.
    expect_label(src,"remote_mbps",build7 ? "Media limit" : "Format selection");
    apply(src,6469,60,"4:2:2");
    expect_request(fd,{'A',5,25,6469,60});
    r.id=5; r.revision=26; r.mbps=6469;
    report(fd,r);
    expect_label(src,"remote_result",build7 ? "Check live reception" : "Capture continues");
    if(build7) {
        expect_label(src,"status","Waiting for media");
        inject(fd,false,8,true);
    }
    expect_label(src,"status","Receiving");
    // AC-024..026. Effective mode is reported independently of saved
    // settings. Only explicit saves write. Device replies may arrive later.
    if (v6) {
        auto live=fr::Report{fr::Snapshot,0,26,6469,60,width,height,{},{},2,fr::DesktopFrames};
        report(fd,live);
        expect_label(src,"capture_mode","Display (DXGI)");
        live.active=fr::AppFrames;
        report(fd,live);
        expect_label(src,"capture_mode","Application (WGC)");
        expect_label(src,"remote_devices","PrivateMonitor updated");
        live.active=fr::Retrying;
        report(fd,live);
        expect_label(src,"capture_mode","Retrying");
        apply(src,6469,60,"4:2:2",true,nullptr,false);
        expect_request(fd,{'A',6,26,6469,60,1});
        live={fr::Saved,6,27,6469,60,width,height,{},{},1,fr::Waiting};
        report(fd,live);
        expect_label(src,"capture_mode","Waiting");
        expect_label(src,"remote_rates","Off");
        auto *saved=obs_source_get_settings(src);
        require(!obs_data_get_bool(saved,"remote_capture"),"off preference lost");
        obs_data_release(saved);
        live.result=fr::Snapshot; live.id=0; live.active=fr::DesktopFrames;
        report(fd,live);
        inject(fd,false,6,true);
        expect_label(src,"capture_mode","Display (DXGI)");
        apply(src,6469,60,"4:2:2");
        expect_request(fd,{'A',7,27,6469,60,2});
        report(fd,{fr::Saved,7,28,6469,60,width,height,{},{},2,fr::Waiting});
        expect_label(src,"capture_mode","Waiting");
        report(fd,{fr::Snapshot,0,28,6469,60,width,height,{},{},2,fr::AppFrames});
        expect_label(src,"capture_mode","Application (WGC)");
    }
    if(v7)exercise_cursors(src,fd);
    auto *writing=obs_source_properties(src);
    auto *stale=obs_source_properties(src);
    obs_property_button_clicked(obs_properties_get(stale,"remote_edit"),src);
    require(enabled(stale,"remote_apply"),"old session had active controls");
    apply(src,9000,60,"4:2:2",true,writing);
    expect_request(fd,{'A',v7?12u:v6?8u:6u,v7?31u:v6?28u:26u,9000,60,0,v7?2u:0u});
    close(fd); // Saved on Windows, but the ACK never arrived.
    expect_label(src,"remote_result","unconfirmed");
    expect_label(src,"capture_mode","Unavailable");
    props=obs_source_properties(src);
    require(!enabled(props,"remote_apply") && !enabled(props,"remote_refresh") &&
            prop(props,"remote_devices").find("Private")==std::string::npos,"disconnect reset");
    obs_properties_destroy(props);
    fd=connect_client(srv);
    require(fd>=0,"reconnect after lost acknowledgement");
    ++reconnects;
    restored_report(fd);
    inject(fd,false,8,true);
    expect_label(src,"remote_rates","9000 Mbps · 60 fps");
    obs_property_button_clicked(obs_properties_get(stale,"remote_apply"),src);
    obs_properties_destroy(stale);
    pollfd unexpected{fd,POLLIN,0};
    require(!poll(&unexpected,1,100),"automatic replay or stale click");
    return fd;
}

// Short samples of the real OBS mixer and renderer, not just the status text.
static void clear_peaks() { for(auto &peak:peaks)peak=0; }
static void expect_sound(const char *what) {
    for(int i=0;i<100;++i) {
        if(peaks[0]>0)return;
        usleep(10000);
    }
    require(false,what);
}
static void clear_frames() {
    for(auto &flag:seen)flag=false;
    good=visible=0;
}
static void expect_frames(int wanted,const char *what) {
    for(int i=0;i<100;++i) {
        if((mismatch?visible:good).load()>=wanted)return;
        usleep(10000);
    }
    std::fprintf(stderr,"Expected %d frames, got %d\n",wanted,(mismatch?visible:good).load());
    require(false,what);
}
static std::string reconnect_text(obs_source_t *src) {
    auto *props=obs_source_properties(src);
    auto text=prop(props,"reconnect_status");
    obs_properties_destroy(props);
    return text;
}
static std::string next_text(obs_source_t *src,const std::string &before,const char *what) {
    for(int i=0;i<150;++i) {
        auto text=reconnect_text(src);
        if(!text.empty() && text!=before) {
            std::printf("Reconnect status, %s: %s\n",what,text.c_str());
            return text;
        }
        usleep(10000);
    }
    std::fprintf(stderr,"Reconnect status stayed at %s\n",before.c_str());
    require(false,what);
    return {};
}
// Neither an unsolicited request nor a replacement connection is allowed.
static void expect_attached(int srv,int fd) {
    pollfd idle[]={{srv,POLLIN,0},{fd,POLLIN,0}};
    require(!poll(idle,2,50),"AC-176 connection replaced or unexpected request");
}
static void expect_ready(obs_source_t *src) {
    for(int i=0;i<150;++i) {
        auto *props=obs_source_properties(src);
        const bool ready=enabled(props,"reconnect_audio") && enabled(props,"reconnect_video") &&
                         enabled(props,"speed") && enabled(props,"remote_refresh");
        obs_properties_destroy(props);
        if(ready)return;
        usleep(10000);
    }
    require(false,"AC-177 reconnect buttons did not become available");
}
static void expect_busy(obs_source_t *src,int fd) {
    auto *props=obs_source_properties(src);
    require(controls_off(props) && !enabled(props,"speed") && !enabled(props,"remote_refresh") &&
            !enabled(props,"remote_apply") && reconnect_rejected(src,props),"AC-177 busy interlock");
    obs_properties_destroy(props);
    pollfd pending{fd,POLLIN,0};
    require(!poll(&pending,1,50),"AC-177 request sent while busy");
}
// Returns the status shown before Windows has answered. Every further click
// in this dialog, or in one that was already open, must be rejected.
static std::string request_reconnect(obs_source_t *src,int fd,bool audio,uint32_t id) {
    const char *key=reconnect_keys[audio?0:1];
    expect_ready(src);
    auto *dialog=obs_source_properties(src);
    auto *other=obs_source_properties(src);
    const auto before=prop(dialog,"reconnect_status");
    require(pressed(src,dialog,key),key);
    for(auto *open:{dialog,other})
        require(reconnect_rejected(src,open) && !pressed(src,open,"remote_refresh") &&
                !pressed(src,open,"speed"),"AC-177 duplicate or conflicting click");
    obs_properties_destroy(other);
    obs_properties_destroy(dialog);
    expect_request(fd,{audio?uint32_t('U'):uint32_t('V'),id,restored().revision,0,0});
    expect_busy(src,fd);
    return next_text(src,before,audio?"audio requested":"video requested");
}

// AC-174..177. Starts on a fresh protocol 8 connection after the settings
// checks, so request IDs start at 1. Returns another fresh connection.
static int exercise_reconnect(obs_source_t *src,int srv,int fd) {
    Sender tx{fd,8,8}; // Continue after the eight frames already sent.
    auto live=restored();
    live.active=fr::DesktopFrames;
    uint32_t serial=0;
    auto reply=[&](uint32_t result,uint32_t id) {
        auto answer=live;
        answer.result=result;
        answer.id=id;
        report(fd,answer);
    };
    // A state or epoch change is always announced before its media.
    auto input=[&](InputState state,bool reopened=false) {
        input_state=state;
        if(reopened)++input_epoch;
        report(fd,live);
    };
    auto accepted=[&](uint32_t id,const std::string &requested) {
        reply(fr::RestartAccepted,id);
        auto text=next_text(src,requested,"accepted");
        expect_busy(src,fd);
        return text;
    };
    auto finish=[&](uint32_t result,uint32_t id) {
        usleep(100000); // Settle earlier snapshots before comparing text.
        const auto before=reconnect_text(src);
        PropertyUpdates updates(src);
        reply(result,id);
        auto text=next_text(src,before,result==fr::Restarted?"restarted":"failed");
        expect_ready(src);
        usleep(100000);
        require(updates.value()>0,"AC-175 result did not update an open form");
        expect_attached(srv,fd);
        return text;
    };
    // Receiver deadline 8 s. Media keeps the socket alive throughout.
    auto expire=[&](uint64_t clicked) {
        for(;;) {
            tx.play(1);
            const auto elapsed=os_gettime_ns()-clicked;
            auto *props=obs_source_properties(src);
            const bool off=reconnect_off(props);
            obs_properties_destroy(props);
            if(elapsed<7000000000ULL)require(off,"AC-177 request expired early");
            else if(!off)break;
            require(elapsed<10500000000ULL,"AC-177 request never expired");
            usleep(250000);
        }
        expect_ready(src);
        expect_attached(srv,fd); // No disconnect and no automatic retry.
        auto text=reconnect_text(src);
        std::printf("Reconnect status, unconfirmed: %s\n",text.c_str());
        return text;
    };

    input(Ready,input_state!=Ready); // Also covers a run without base audio.
    tx.play(12);
    expect_label(src,"status","7.1");
    expect_ready(src);
    {
        auto *props=obs_source_properties(src);
        require_order(props);
        require(prop(props,"reconnect_audio").find("Reconnect audio")!=std::string::npos &&
                prop(props,"reconnect_video").find("Reconnect video")!=std::string::npos,"reconnect button names");
        obs_properties_destroy(props);
    }

    // AC-176. Reopen audio in the same format. Pictures never stop.
    const auto audio_requested=request_reconnect(src,fd,true,++serial);
    const auto audio_accepted=accepted(serial,audio_requested);
    clear_frames();
    input(Opening);
    tx.play(30,Pictures);
    expect_frames(15,"AC-176 video stopped during an audio restart");
    usleep(150000);
    clear_peaks();
    input(Ready,true);
    tx.play(20,Both,false);
    expect_sound("AC-176 no audio after its restart");
    const auto succeeded=finish(fr::Restarted,serial);
    require(succeeded!=audio_requested && succeeded!=audio_accepted,"AC-177 success looks like a pending request");
    expect_label(src,"status","7.1");

    // AC-176. Video startup outlasts the 100 ms audio buffer by far.
    tx.play(12);
    usleep(250000);
    const auto video_requested=request_reconnect(src,fd,false,++serial);
    accepted(serial,video_requested);
    live.active=fr::Waiting;
    report(fd,live);
    clear_peaks();
    tx.play(30,Sound,false);
    expect_sound("AC-176 audio stopped during a slow video restart");
    live.active=fr::DesktopFrames;
    report(fd,live);
    clear_frames();
    tx.play(40);
    expect_frames(15,"AC-176 no video after its restart");
    finish(fr::Restarted,serial);
    expect_label(src,"status","Receiving");

    // Failure after acceptance, then an immediate failure.
    auto requested=request_reconnect(src,fd,false,++serial);
    accepted(serial,requested);
    const auto failed=finish(fr::RestartFailed,serial);
    require(failed!=succeeded,"AC-177 failure looks like success");
    requested=request_reconnect(src,fd,true,++serial);
    require(finish(fr::RestartFailed,serial)!=succeeded,"AC-177 immediate failure looks like success");
    tx.play(6);
    expect_label(src,"status","Receiving");

    // AC-174/175. The Windows mix changes first. The received layout only
    // changes with its media. Nothing here was requested from OBS.
    std::strcpy(live.playback,"PrivateSpeakers / Stereo mix");
    input(Opening);
    expect_label(src,"remote_devices","Stereo mix");
    expect_label(src,"status","7.1");
    for(const auto &[mix,label]:{std::pair{2u,"Stereo 2.0"},std::pair{6u,"5.1"},std::pair{8u,"7.1"},
                                 std::pair{8u,"7.1"}}) { // The last one reopens the same format.
        usleep(250000);
        clear_peaks();
        input(Opening);
        tx.play(4,Pictures);
        input(Ready,true);
        tx.mix=mix;
        tx.play(20,Both,false);
        expect_label(src,"status",label);
        expect_sound("AC-174 no audio after an input change");
        tx.play(6);
        expect_attached(srv,fd);
        expect_ready(src);
    }
    // Missing or unsupported audio must leave the picture running.
    for(auto state:{Unavailable,Unsupported,InputError}) {
        input(state);
        tx.mix=0;
        clear_frames();
        tx.play(30,Pictures);
        expect_frames(15,"AC-174 video stopped without audio");
        expect_label(src,"status","No audio");
        expect_attached(srv,fd);
    }
    input(Ready,true);
    tx.mix=8;
    clear_peaks();
    tx.play(20,Both,false);
    expect_label(src,"status","7.1");
    expect_sound("AC-174 audio did not recover");

    // AC-175. An epoch change must not rebuild a form with a draft.
    expect_ready(src);
    {
        auto *editor=obs_source_properties(src);
        auto *other=obs_source_properties(src);
        require(pressed(src,editor,"remote_edit"),"begin edit before input change");
        auto *draft=obs_data_create();
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_data_set_string(draft,"sender","127.0.0.1");
        obs_data_set_int(draft,"remote_mbps",7000);
        obs_data_set_int(draft,"remote_fps",60);
        obs_data_set_bool(draft,"remote_capture",true);
        obs_properties_apply_settings(editor,draft);
        obs_data_release(draft);
        require(controls_off(editor) && reconnect_rejected(src,editor) && reconnect_rejected(src,other) &&
                enabled(editor,"remote_apply"),"AC-175 reconnect during a Windows draft");
        usleep(100000);
        PropertyUpdates updates(src);
        input(Opening);
        input(Ready,true);
        tx.play(8);
        usleep(100000);
        require(updates.value()==0 && pressed(src,editor,"stats_refresh") && controls_off(editor) &&
                enabled(editor,"remote_apply") &&
                prop(editor,"remote_preview").find("4:2:2")!=std::string::npos,
                "AC-175 input change disturbed a Windows draft");
        require(pressed(src,editor,"remote_edit"),"discard edit after input change");
        obs_properties_destroy(other);
        obs_properties_destroy(editor);
    }
    expect_ready(src);
    for(const char *key:{"local","sender","port"}) {
        auto *editor=obs_source_properties(src);
        auto *other=obs_source_properties(src);
        auto *draft=obs_data_create();
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_data_set_string(draft,"sender","127.0.0.1");
        obs_data_set_string(draft,key,"1");
        obs_property_modified(obs_properties_get(editor,key),draft);
        obs_data_release(draft);
        require(controls_off(editor) && reconnect_rejected(src,editor) && reconnect_rejected(src,other),
                "AC-177 reconnect during an endpoint draft");
        obs_properties_destroy(other);
        obs_properties_destroy(editor);
    }
    expect_ready(src);
    expect_attached(srv,fd);

    // A pending refresh uses the same ID sequence and blocks both buttons.
    {
        auto *dialog=obs_source_properties(src);
        require(pressed(src,dialog,"remote_refresh"),"refresh between reconnects");
        require(reconnect_rejected(src,dialog),"AC-177 reconnect during refresh");
        obs_properties_destroy(dialog);
        expect_request(fd,{'R',++serial,0,0,0});
        expect_busy(src,fd);
        reply(fr::Snapshot,serial);
        expect_ready(src);
    }

    // No answer at all. Late answers must not complete the next request.
    auto clicked=os_gettime_ns();
    requested=request_reconnect(src,fd,true,++serial);
    const auto expired=serial;
    auto unconfirmed=expire(clicked);
    require(unconfirmed!=requested && unconfirmed!=succeeded && unconfirmed!=failed,
            "AC-177 unconfirmed result is not distinguished");
    requested=request_reconnect(src,fd,false,++serial);
    reply(fr::RestartAccepted,expired);
    reply(fr::Restarted,expired);
    tx.play(6);
    expect_busy(src,fd);
    require(reconnect_text(src)==requested,"AC-177 late answer changed the next request");
    accepted(serial,requested);
    finish(fr::Restarted,serial);

    // Accepted, but the final result arrives only after the deadline.
    clicked=os_gettime_ns();
    requested=request_reconnect(src,fd,true,++serial);
    const auto last_accepted=accepted(serial,requested);
    unconfirmed=expire(clicked);
    require(unconfirmed!=requested && unconfirmed!=last_accepted && unconfirmed!=succeeded && unconfirmed!=failed,
            "AC-177 accepted request reported a result without confirmation");
    reply(fr::RestartFailed,serial);
    tx.play(6);
    expect_ready(src);
    expect_attached(srv,fd);
    expect_label(src,"status","Receiving");

    // Requests belong to one source. Removing it while busy affects no other.
    {
        const auto state=input_state, epoch=input_epoch;
        auto *settings=obs_data_create();
        obs_data_set_string(settings,"local","127.0.0.1");
        obs_data_set_string(settings,"sender","127.0.0.1");
        auto *other=obs_source_create("framerelay","Second reconnect",settings,nullptr);
        obs_data_release(settings);
        require(other,"create second reconnect source");
        obs_source_inc_showing(other);
        obs_source_inc_active(other);
        const int peer=connect_client(srv);
        require(peer>=0,"connect second reconnect source");
        report(peer,live);
        Sender second{peer};
        second.recorded=false;
        second.play(3);
        expect_label(other,"status","Receiving");
        request_reconnect(other,peer,true,1);
        expect_ready(src);
        expect_attached(srv,fd);
        obs_source_dec_active(other);
        obs_source_dec_showing(other);
        obs_source_release(other);
        expect_disconnect(peer,1500);
        input_state=state;
        input_epoch=epoch;
        tx.play(6);
        expect_ready(src);
        expect_attached(srv,fd);
    }

    // Losing the connection leaves the result unknown and never replays it.
    auto *old=obs_source_properties(src);
    requested=request_reconnect(src,fd,false,++serial);
    const auto lost=accepted(serial,requested);
    close(fd);
    const auto interrupted=next_text(src,lost,"connection lost");
    require(interrupted!=requested && interrupted!=succeeded,"AC-177 lost request reported as pending or complete");
    fd=connect_client(srv);
    require(fd>=0,"reconnect after a lost restart");
    ++reconnects;
    input_state=Opening;
    input_epoch=0; // Unknown until the first device opens.
    restored_report(fd);
    input_state=Ready;
    input_epoch=1;
    restored_report(fd);
    Sender{fd}.play(12);
    expect_label(src,"status","Receiving");
    expect_ready(src);
    require(reconnect_rejected(src,old),"AC-177 button from an earlier connection");
    obs_properties_destroy(old);
    expect_attached(srv,fd);
    request_reconnect(src,fd,true,1); // IDs start again with the connection.
    live=restored();
    reply(fr::RestartAccepted,1);
    ++input_epoch;
    report(fd,live);
    finish(fr::Restarted,1);
    std::puts("Separate audio and video reconnects, input changes and unconfirmed results passed.");
    return fd;
}
// AC-123/124. A legacy scene lacks a port. Test its new default alongside
// an independent source with offline edits, reload and live port changes.
static int loopback_socket(uint16_t port) {
    int fd=socket(AF_INET,SOCK_STREAM,0),one=1;
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons(port);
    require(fd>=0 && !setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one) &&
            !bind(fd,reinterpret_cast<sockaddr*>(&addr),sizeof addr),"bind loopback port");
    return fd;
}
static void exercise_ports(int standard) {
    require(v6 && !getenv("FR_LEGACY"),"FR_PORTS needs protocol 6, 7 or 8 (FR_CONTROL=1)");
    const int custom=loopback_socket(42111),legacy=loopback_socket(fr::legacy_port);
    require(!listen(legacy,1),"listen on legacy port");
    auto activate=[](obs_source_t *src) {
        require(src,"create port fixture");
        obs_source_inc_showing(src);
        obs_source_inc_active(src);
    };
    auto remove=[](obs_source_t *src) {
        obs_source_dec_active(src);
        obs_source_dec_showing(src);
        obs_source_release(src);
    };
    auto commit=[](obs_source_t *src,const char *value) {
        auto *change=obs_data_create();
        obs_data_set_string(change,"port",value);
        obs_source_update(src,change);
        obs_data_release(change);
    };
    auto *data=obs_data_create();
    obs_data_set_string(data,"local","127.0.0.1");
    obs_data_set_string(data,"sender","127.0.0.1");
    obs_data_set_int(data,"unrelated",17);
    auto *other=obs_source_create("framerelay","Old scene",data,nullptr);
    obs_data_release(data);
    data=obs_data_create();
    obs_data_set_string(data,"local","127.0.0.1");
    obs_data_set_string(data,"sender","127.0.0.1");
    obs_data_set_int(data,"unrelated",17);
    obs_data_set_int(data,"port",42110); // A malformed saved type must never select a port.
    auto *src=obs_source_create("framerelay","Bad port",data,nullptr);
    obs_data_release(data);
    activate(src);
    expect_label(src,"status","Invalid TCP port");
    commit(src,"42111"); // Bound but not listening. No unintended service can answer.
    // A local firewall can silently drop the SYN instead of returning RST.
    bool offline=false;
    for (int i=0; i<250 && !offline; ++i) {
        auto *props=obs_source_properties(src);
        const auto message=prop(props,"status");
        obs_properties_destroy(props);
        offline=message.starts_with("Connection refused") || message.starts_with("Connection timed out");
        if (!offline) usleep(10000);
    }
    require(offline,"unavailable port must fail offline");
    expect_label(src,"status","Configured TCP port 42111");
    pollfd idle[]={{standard,POLLIN,0},{legacy,POLLIN,0}};
    require(!poll(idle,2,1150),"port mismatch fell back to another listener");
    auto *saved=obs_source_get_settings(src);
    auto *copy=obs_data_create_from_json(obs_data_get_json(saved));
    obs_data_release(saved);
    remove(src);
    obs_wait_for_destroy_queue();
    require(copy && std::string_view(obs_data_get_string(copy,"port"))=="42111" &&
            obs_data_get_int(copy,"unrelated")==17,"offline port persistence");
    src=obs_source_create("framerelay","Restored",copy,nullptr);
    obs_data_release(copy);
    require(!listen(custom,1),"listen on custom port");
    activate(other);
    activate(src);
    int peer=connect_client(standard);
    int fd=connect_client(custom);
    require(peer>=0 && fd>=0,"default and saved ports");
    expect_label(other,"status","Configured TCP port 42110");
    auto *old=obs_source_get_settings(other);
    require(std::string_view(obs_data_get_string(old,"port"))=="42110" &&
            obs_data_get_int(old,"unrelated")==17,"default migration");
    obs_data_release(old);
    auto ready=[&] {
        report(fd,{fr::Snapshot,0,1,4000,60,width,height,{},{}});
        inject(fd,false,2,true);
        expect_label(src,"status","Receiving");
        expect_label(src,"remote_rates","4000 Mbps");
    };
    ready();
    if(v8)expect_ready(src);
    auto *edit=obs_source_properties(src);
    auto *field=obs_properties_get(edit,"port");
    require(field && obs_property_text_type(field)==OBS_TEXT_DEFAULT &&
            (obs_properties_get_flags(edit)&OBS_PROPERTIES_DEFER_UPDATE),"deferred port input");
    for(auto word:{"42110","52110","reserve","offline","video and audio"})
        require(prop(edit,"port_notice").find(word)!=std::string::npos,"port instructions");
    require(obs_property_button_clicked(obs_properties_get(edit,"speed"),src),"arm on custom port");
    auto *draft=obs_source_get_settings(src);
    obs_data_set_string(draft,"port","52110");
    obs_property_modified(field,draft);
    require(!enabled(edit,"remote_refresh") && !enabled(edit,"speed_confirm") &&
            !obs_property_button_clicked(obs_properties_get(edit,"speed_confirm"),src) &&
            !enabled(edit,"rx_start") && controls_off(edit) && reconnect_rejected(src,edit),
            "draft port interlocks");
    expect_label(src,"status","Configured TCP port 42111");
    pollfd pending[]={{legacy,POLLIN,0},{fd,POLLIN,0}};
    require(!poll(pending,2,100),"draft port affected live session");
    obs_data_set_string(draft,"port","42111");
    obs_property_modified(field,draft);
    obs_data_release(draft);
    require(obs_property_button_clicked(obs_properties_get(edit,"speed"),src),"rearm after discard");
    commit(src,"52110");
    expect_disconnect(fd,1500);
    fd=connect_client(legacy);
    require(fd>=0,"manual legacy port");
    expect_label(src,"status","Configured TCP port 52110");
    auto *fresh=obs_source_properties(src);
    require(!obs_properties_get(fresh,"remote_rates"),"previous remote settings leaked");
    obs_properties_destroy(fresh);
    ready(); // Same settings, different session. Old callbacks must still fail.
    require(!obs_property_button_clicked(obs_properties_get(edit,"remote_refresh"),src) &&
            !obs_property_button_clicked(obs_properties_get(edit,"speed_confirm"),src) &&
            reconnect_rejected(src,edit),"stale control after port change");
    obs_properties_destroy(edit);
    commit(src,"");
    expect_disconnect(fd,1500);
    expect_label(src,"status","Invalid TCP port");
    pollfd all[]={{standard,POLLIN,0},{custom,POLLIN,0},{legacy,POLLIN,0},{peer,POLLIN,0}};
    require(!poll(all,4,150),"empty port selected a fallback or affected the other source");
    remove(src);
    remove(other);
    expect_disconnect(peer,1500);
    close(custom);
    close(legacy);
    std::puts("Per-source TCP ports, offline save, live change and session isolation passed.");
}

int main(int argc,char **argv) {
    if(argc!=4)return 2;
    const auto trace_dir=trace_directory(argv[1]);
    signal(SIGPIPE,SIG_IGN);bool speed=getenv("FR_SPEED")!=nullptr;
    // AC-051. Keep the short control test by default and allow an explicit
    // 180-second speed test with the same control fixtures.
    bool cancel=(control && !speed) || getenv("FR_CANCEL")!=nullptr;
    bool packed=getenv("FR_PACKED")!=nullptr;
    require(!(raise_qos || large) || split,"FR_QOS=1 and FR_LARGE_BUFFERS=1 need FR_SPLIT=1");
    require(fail_setup+fail_runtime+qos_stall+restore_fail+apply_fail+
            large_socket_fail+large_setup_fail+large_stall<=1,"run one fault at a time");
    require(!(qos_stall || restore_fail || apply_fail) || raise_qos,"priority faults need FR_QOS=1");
    require(!large_fault || large,"large buffer faults need FR_LARGE_BUFFERS=1");
    require(!fallback || (split && !trace),"run split failures with FR_SPLIT=1 and recording disabled");
    require(!(qos_stall || large_stall) || (!trace && !control && !speed && !cancel),
            "run delivery stalls separately");
    require(!reconnect_test || (v8 && !getenv("FR_LEGACY")),
            "FR_RECONNECT=1 needs FR_CONTROL=1 without an older sender build");
    // Protocol 8 waits out two eight-second receiver deadlines.
    alarm((speed?210:25)+(getenv("FR_ERRORS")?46:0)+(v8?60:0)+15);
    probe_receive_buffer();
    if(control) {
        base_get_log_handler(&original_log,&log_context);
        base_set_log_handler(check_log,nullptr);
    }
    if(!obs_startup("en-US",nullptr,nullptr))return 3;
    if (channels!=0 && channels!=2 && channels!=6 && channels!=8) return 15;
    obs_audio_info ai{48000,outputs==2?SPEAKERS_STEREO:outputs==6?SPEAKERS_5POINT1:SPEAKERS_7POINT1};
    obs_video_info vi{argv[3],60,1,width,height,width,height,sdr_output?VIDEO_FORMAT_NV12:VIDEO_FORMAT_P010,0,true,
                      sdr_output?VIDEO_CS_709:VIDEO_CS_2100_PQ,VIDEO_RANGE_PARTIAL,OBS_SCALE_BILINEAR};
    if(!obs_reset_audio(&ai)||obs_reset_video(&vi))return 4;
    obs_set_video_levels(300,1000);
    int srv=loopback_socket(fr::port);
    if(listen(srv,1))return 5;
    obs_module_t *mod=nullptr;
    if(obs_open_module(&mod,argv[1],argv[2])||!obs_init_module(mod))return 6;
    if(getenv("FR_PORTS") && !std::strcmp(getenv("FR_PORTS"),"1"))exercise_ports(srv);
    auto *d=obs_data_create();
    obs_data_set_string(d,"local","127.0.0.1");
    obs_data_set_string(d,"sender","127.0.0.1");
    auto *src=obs_source_create("framerelay","Test",d,nullptr);
    obs_data_release(d);
    if(!src || !identity(src))return 7;
    auto *generic=obs_get_source_properties("framerelay");
    require(generic && !obs_property_button_clicked(obs_properties_get(generic,"speed"),src) &&
            !obs_property_button_clicked(obs_properties_get(generic,"speed_confirm"),src),
            "AC-097 type-only properties cannot authorize speed tests");
    require(reconnect_off(generic) && reconnect_rejected(src,generic),
            "AC-177 type-only properties cannot authorize reconnects");
    require_order(generic);
    obs_properties_destroy(generic);
    expect_pending_defaults(src); // AC-047. Requested before any connection.
    if(trace) {
        auto *props=obs_source_properties(src);
        require(prop(props,"rx_status").starts_with("Off") && !enabled(props,"rx_start") &&
                !enabled(props,"rx_stop"),"trace enabled before reception");
        obs_properties_destroy(props);
    }
    auto *scene=obs_scene_create("Loopback");
    auto *item=obs_scene_add(scene,src);
    obs_source_set_audio_mixers(src,1);
    obs_add_raw_video_callback(nullptr,video,nullptr);
    obs_add_raw_audio_callback(0,nullptr,audio,nullptr);
    pollfd waiting{srv,POLLIN,0};
    if(poll(&waiting,1,200)!=0)return 9;
    bool errors=getenv("FR_ERRORS")!=nullptr;
    if(errors)reject_bad_endpoints(srv);
    obs_set_output_source(0,obs_scene_get_source(scene));
    if(errors) {
        PropertyUpdates failures(src);
        for (int protocol : {8,7,6,5,4}) for (int fault=0;fault<3;fault++) {
            int bad_fd=handshake(srv,fr::hello8);
            if(protocol<8)bad_fd=downgrade(srv,bad_fd,fr::hello7);
            if(protocol<7)bad_fd=downgrade(srv,bad_fd,fr::hello6);
            if(protocol<6)bad_fd=downgrade(srv,bad_fd,fr::hello5);
            if(protocol==4)bad_fd=downgrade(srv,bad_fd,fr::hello4);
            if(bad_fd<0)return 16;
            failures.reset();
            auto bad_id=fr::identity("1.2.3","7");
            bad_id[0]='?';
            if(fault==2) {
                // The client must time out even if no bytes arrive.
                pollfd dropped{bad_fd,POLLIN,0};
                if(poll(&dropped,1,6500)<=0)return 17;
            } else write_all(bad_fd,bad_id.data(),fault==0?5:bad_id.size());
            close(bad_fd);
            usleep(180000);
            auto *props=obs_source_properties(src);
            // The first error and subsequent changes must update an open form.
            if(fault!=1) require(failures.value()>0,"AC-096 missed connection error transition");
            auto diagnostic=prop(props,"diagnostics");
            std::printf("Fault: %s\n",diagnostic.c_str());
            if(diagnostic.find(fault==2?"timed out":"Invalid or incomplete")==std::string::npos ||
               prop(props,"sender_version")!="Windows Sender not connected")return 18;
            obs_properties_destroy(props);
        }
    }
    int fd=exercise_defaults(src,srv,packed);
    fd=select_receiver(src,srv,fd,packed);
    {
        // Neither manual changes nor fallbacks reach a source created from
        // the live settings of this one.
        auto *copy=obs_source_get_settings(src);
        auto *other=obs_source_create("framerelay","Isolated",copy,nullptr);
        obs_data_release(copy);
        require(other,"second source");
        expect_pending_defaults(other);
        if(raise_qos && !fallback && !stall && !apply_fail && !restore_fail && !large_fault) {
            // AC-065. Both sources are active and receiving on separate sockets.
            const auto primary=reconnects;
            connected=false;
            auto *second=obs_scene_add(scene,other);
            require(second,"second scene item");
            int other_fd=start_split(other,srv,packed);
            click_switch(other,other_fd,"rx_qos_switch");
            other_fd=resume(other,srv,packed,split_mode);
            inject(fd,packed,3,true);
            expect_label(src,"rx_qos",raised);
            expect_label(other,"rx_qos",normal_priority);
            expect_large_active(other);
            expect_label(other,"diagnostics","Reconnects 1 ");
            obs_sceneitem_remove(second);
            expect_disconnect(other_fd,1500);
            connected=true;
            reconnects=primary;
        }
        obs_source_release(other);
    }
    const bool arm_during_stream =trace && !cancel && !speed && !errors;
    if(trace && !arm_during_stream) {
        inject(fd,packed,15,true);
        expect_label(src,"status","Receiving");
        usleep(100000); // Drain warmup media before arming the recorder.
        sent.clear();
        trace_click(src,true);
    }
    if(control)fd=exercise_control(src,srv,fd);
    if(v8)fd=exercise_reconnect(src,srv,fd);
    obs_properties_t *prior_session=nullptr;
    if(errors){
        inject(fd,packed,10,true);
        usleep(100000);
        prior_session=obs_source_properties(src);
        require(obs_property_button_clicked(obs_properties_get(prior_session,"speed"),src),"arm before disconnect");
        close(fd);
        fd=connect_client(srv);
        if(fd<0)return 19;
        ++reconnects;
    }
    if(speed || cancel) {
        inject(fd,packed,15,true); // Peaks must come from the resumed stream.
        usleep(100000);
        if(!benchmark(src,fd,cancel))return 12;
        close(fd);
        if(poll(&waiting,1,4000)<=0)return 13;
        fd=connect_client(srv);
        if(fd<0)return 14;
        ++reconnects;
        if(control)restored_report(fd);
    }
    // Only count frames after the connection has been re-established.
    clear_frames();
    clear_peaks();
    {
        PropertyUpdates updates(src);
        inject(fd,packed,count,false,arm_during_stream ? src : nullptr,&updates);
        require(updates.value()==0,"AC-096 media counters triggered a rebuild");
    }
    usleep(350000);
    if(cancel) {
        // Rebuild after Cancel with a still-uncommitted address and a live
        // connection. Even a stale Start click must not hit the old address.
        auto *rebuilt=obs_source_properties(src);
        auto *button=obs_properties_get(rebuilt,"speed");
        if(!button || obs_property_button_clicked(button,src))return 20;
        auto *draft=obs_source_get_settings(src);
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_property_modified(obs_properties_get(rebuilt,"local"),draft);
        obs_data_release(draft);
        obs_properties_destroy(rebuilt);
    }
    auto *props=obs_source_properties(src);
    auto *status=obs_properties_get(props,"status");
    auto *speed_button=obs_properties_get(props,"speed");
    std::string msg=status?obs_property_description(status):"";
    bool controls=identity(src) && speed_button && obs_property_enabled(speed_button);
    // Every selection must survive the reconnects and speed test above.
    if(!ends_inline) {
        require(prop(props,"rx_large").find(large_fault?"reverted to normal":large?"Queue active":
                normal_buffers)!=std::string::npos,"large buffer status on resumed media");
        require(prop(props,"rx_qos").find(restore_fail?"Restore failed":apply_fail?"Request rejected":
                raise_qos?raised:normal_priority)!=std::string::npos,"QoS status on resumed media");
    }
    auto rates=prop(props,"media_stats");
    auto sender=prop(props,"sender_version");
    auto diag=prop(props,"diagnostics");
    const auto rx_mode=prop(props,"rx_mode");
    std::printf("Peer: %s\nStats: %s\nDiagnostic: %s\n",sender.c_str(),rates.c_str(),diag.c_str());
    require_order(props);
    // AC-177. An older sender keeps both buttons disabled with a reason. The
    // final socket check proves that these clicks sent nothing.
    if(v8)controls &= enabled(props,"reconnect_audio") && enabled(props,"reconnect_video");
    else require(reconnect_off(props) && reconnect_rejected(src,props),"AC-177 older sender accepts reconnects");
    controls &= sender==(v8 ? "Windows Sender 0.1.39 · Build 45 · Protocol 8" : v7 ?"Windows Sender 0.1.31 · Build 37 · Protocol 7" : v6 ? (build17 ? "Windows Sender 0.1.12 · Build 17 · Protocol 6" :
                                    "Windows Sender 0.1.13 · Build 18 · Protocol 6") : control ? (build7 ? "Windows Sender 0.1.2 · Build 7 · Protocol 5" :
                                     "Windows Sender 0.1.4 · Build 9 · Protocol 5") :
                          getenv("FR_LEGACY") ? "Windows Sender version unavailable · Protocol 3" :
                          "Windows Sender 0.1.1 · Build 5 · Protocol 4");
    if(v7) {
        controls &= prop(props,"cursor_saved").find("DXGI Off · WGC On")!=std::string::npos;
    } else {
        controls &= prop(props,"cursor_status").find("protocol 7")!=std::string::npos &&
            !obs_properties_get(props,"remote_cursor_dxgi") && !obs_properties_get(props,"remote_cursor_wgc") &&
            !obs_properties_get(props,"cursor_saved");
    }
    if(control)controls &= prop(props,"remote_rates").find("9000 Mbps · 60 fps")!=std::string::npos;
    else controls &= !enabled(props,"remote_apply") && !enabled(props,"remote_refresh");
    double hz=0,mbps=0;
    unsigned long long gaps=999;
    controls &= sscanf(rates.c_str(),"Target 60 fps · Received %lf fps · Media %lf Mbps · Skipped video ticks %llu",
                       &hz,&mbps,&gaps)==3 && hz>0 && mbps>0 && gaps==(errors?2u:0u);
    // FR_DEFAULTS=1 alone must reach all three options without a reconnect.
    require(!defaults || control || speed || cancel || errors || fallback || stall || large_fault ||
            restore_fail || !reconnects,"unexpected reconnect with defaults");
    controls &= diag.starts_with("Reconnects "+std::to_string(reconnects)+" ");
    if(!control && !fallback && !qos_stall && !large_fault)controls &= diag.find(errors || restore_fail?"Connection lost":"Last error: none")!=std::string::npos;
    controls &= rx_mode.find(ends_inline?inline_mode:split_mode)!=std::string::npos;
    controls &= msg.find(hdr?"HDR PQ":"SDR Rec.709")!=std::string::npos;
    controls &= msg.find(channels==8?"7.1":channels==6?"5.1":channels?"Stereo 2.0":"No audio")!=std::string::npos;
    if (channels && outputs!=channels) controls &= msg.find("channel layout")!=std::string::npos;
    if (hdr && mismatch) controls &= msg.find("color space")!=std::string::npos;
    std::printf("Status: %s\nReceive mode: %s\n",msg.c_str(),rx_mode.c_str());
    obs_properties_destroy(props);
    if(trace && !trace_fail)trace_click(src,false);
    if(errors) {
        // AC-097. An old confirmation never targets the next socket.
        require(!obs_property_button_clicked(obs_properties_get(prior_session,"speed_confirm"),src),
                "stale speed confirmation");
        obs_properties_destroy(prior_session);
        // AC-096. Settle any explicit diagnostics stop before sampling.
        if(trace) usleep(250000);
        auto *editing=obs_source_properties(src);
        auto *draft=obs_data_create();
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_data_set_string(draft,"sender","127.");
        controls &= !obs_property_modified(obs_properties_get(editing,"sender"),draft);
        obs_data_release(draft);
        // Even a stale Start button must not send a test request to the old IP.
        controls &= !obs_property_button_clicked(obs_properties_get(editing,"speed"),src);
        controls &= controls_off(editing) && reconnect_rejected(src,editing);
        controls &= !obs_property_button_clicked(obs_properties_get(editing,"rx_switch"),src);
        PropertyUpdates updates(src);
        usleep(2100000);
        controls &= updates.value()==0;
        controls &= obs_property_button_clicked(obs_properties_get(editing,"stats_refresh"),src);
        controls &= controls_off(editing) &&
            prop(editing,"media_stats").find("Received 0.0 fps · Media 0.00 Mbps")!=std::string::npos;
        obs_properties_destroy(editing);
        usleep(1150000);
        controls &= updates.value()==0;
        auto *idle=obs_source_properties(src);
        auto stalled=prop(idle,"media_stats");
        std::printf("Stalled: %s\n",stalled.c_str());
        controls &= stalled.find("Received 0.0 fps · Media 0.00 Mbps · Skipped video ticks 2")!=std::string::npos;
        obs_properties_destroy(idle);
    }
    obs_remove_raw_video_callback(video,nullptr);
    obs_remove_raw_audio_callback(0,audio,nullptr);
    obs_set_output_source(0,nullptr);
    pollfd pending{fd,POLLIN,0};
    char extra{};
    bool closed=poll(&pending,1,1500)>0 && recv(fd,&extra,1,0)==0;
    close(fd);close(srv);
    obs_sceneitem_remove(item);
    obs_scene_release(scene);
    {
        // AC-047. Recreating the source from OBS settings, as an existing scene
        // does, requests the defaults again whatever this instance used.
        auto *saved=obs_source_get_settings(src);
        auto *recreated=obs_source_create("framerelay","Recreated",saved,nullptr);
        obs_data_release(saved);
        require(recreated,"recreate source from OBS settings");
        expect_pending_defaults(recreated);
        obs_source_release(recreated);
    }
    obs_source_release(src);
    obs_wait_for_destroy_queue();
    obs_shutdown();
    verify_trace(trace_dir,speed || cancel || errors);
    if(control)require(!device_logged,"device metadata in libobs logs");
    std::printf("%s %s=%d/%u mismatches=%d disconnected=%d peaks:",hdr?"PQ":"SDR",
                mismatch?"visible":"unique",mismatch?visible.load():good.load(),count,bad.load(),closed);
    bool ok=closed && controls && !bad && (mismatch?visible>0:good>=int(count)*95/100);
    for(unsigned i=0;i<outputs;i++){
        const int peak=peaks[i];
        std::printf(" %d",peak);
        if (wider && channels==2) {
            if(i<2) ok &= peak>0;
        } else if (mismatch) ok &= channels?peak>0:peak==0;
        else ok &= std::abs(peak-(channels?200*int(i+1):0))<5;
    }
    std::puts("");
    return ok?0:11;
}
