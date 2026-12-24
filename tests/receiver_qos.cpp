// AC-065/066. Test the policy independently of the current machine's load.
#include "../mac/receiver_qos.hpp"
#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace fr::rx;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

struct Fake {
    inline static QoSValue value;
    inline static int reads, writes, fail_read, fail_write;
    static void reset(qos_class_t cls = QOS_CLASS_DEFAULT, int rel = -3) {
        reads = writes = fail_read = fail_write = 0;
        value = {cls, rel};
    }
    static bool read(QoSValue &q) {
        q = value;
        return ++reads != fail_read;
    }
    static bool set(QoSValue q) {
        if (++writes == fail_write) return false;
        value = q;
        return true;
    }
};
using Scope = ScopedQoS<Fake>;

int main()
{
    for (auto c : {QOS_CLASS_UNSPECIFIED, QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INITIATED}) {
        Fake::reset(c, 0);
        Scope s;
        CHECK(s.enter() == (c == QOS_CLASS_UNSPECIFIED ? QoSState::Unavailable : QoSState::AlreadyHigh));
        CHECK(s.leave() && Fake::writes == 0);
    }
    Fake::reset();
    Fake::fail_read = 1;
    CHECK(Scope{}.enter() == QoSState::Unavailable && !Fake::writes);
    Fake::reset();
    Fake::fail_write = 1;
    CHECK(Scope{}.enter() == QoSState::Rejected && Fake::writes == 1);
    Fake::reset();
    const auto prior = Fake::value;
    Fake::fail_read = 2;
    CHECK(Scope{}.enter() == QoSState::Unverified && Fake::value == prior);
    for (int i : {1,2}) {
        Fake::reset();
        if (i == 1) Fake::fail_write = 2;
        else Fake::fail_read = 3;
        Scope s;
        CHECK(s.enter() == QoSState::Raised && !s.leave());
        CHECK(s.enter() == QoSState::RestoreFailed && !s.leave() && Fake::writes == 2);
    }
    Fake::reset();
    {
        Scope s;
        for (int i = 0; i < 256; ++i) {
            CHECK(s.enter() == QoSState::Raised && s.enter() == QoSState::Raised);
            CHECK(s.leave() && Fake::value == prior);
        }
        CHECK(Fake::writes == 512);
        CHECK(s.enter() == QoSState::Raised);
    }
    CHECK(Fake::value == prior);
    // Two independent live readers, one elevated, no change to their creator.
    QoSValue parent, after;
    CHECK(ThreadQoS::read(parent));
    std::barrier sync(2);
    std::array<std::thread,2> readers;
    for (int i = 0; i < 2; ++i) {
        readers[i] = std::thread([i,&sync] {
            const QoSValue base{QOS_CLASS_DEFAULT, -2};
            CHECK(ThreadQoS::set(base));
            QoSValue actual;
            ReceiverQoS q;
            if (i) CHECK(q.enter() == QoSState::Raised);
            sync.arrive_and_wait();
            CHECK(ThreadQoS::read(actual));
            CHECK((actual == (i ? QoSValue{QOS_CLASS_USER_INITIATED, 0} : base)));
            sync.arrive_and_wait();
            CHECK(q.leave() && ThreadQoS::read(actual) && actual == base);
        });
    }
    for (auto &t : readers) t.join();
    CHECK(ThreadQoS::read(after) && after == parent);
}
