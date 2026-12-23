// AC-059. Synthetic OBS output state and frontend lifecycle transitions.
#include "../mac/output_activity.hpp"
#include "../mac/upgrade_gate.hpp"
#include <cstdlib>
#include <iostream>

using fr::upgrade::OutputActivity;
using Output = OutputActivity::Output;

#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; std::abort(); } } while (0)

int main()
{
    using fr::upgrade::Gate;
    using State = Gate::State;
    Gate wait(false), verify(true);
    CHECK(wait.ready(State::closed, -1));
    CHECK(!wait.ready(State::idle, 42));
    for (int i = 0; i < 100000; ++i) {
        CHECK(!wait.ready(State::unknown, 42)); // No timeout while active or uncertain.
        CHECK(!verify.ready(State::idle, 42)); // Refused quit.
    }
    CHECK(!wait.ready(State::idle, 42));
    CHECK(!wait.ready(State::idle, 43)); // Relaunch.
    CHECK(!wait.ready(State::unknown, -1)); // Multiple instances or lookup error.
    CHECK(!wait.ready(State::idle, 43));
    CHECK(wait.ready(State::idle, 43));
    CHECK(!verify.ready(State::unknown, -1));
    CHECK(verify.ready(State::closed, -1));
    CHECK(!wait.ready(State::idle, -1));
    CHECK(!wait.ready(State::unknown, 43));
    CHECK(wait.ready(State::closed, -1)); // Manual close while waiting.

    OutputActivity activity;
    CHECK(!activity.idle(false));
    activity.busy(Output::recording);
    activity.stopped(Output::recording);
    CHECK(!activity.idle(false));
    activity.loaded();
    CHECK(activity.idle(false));
    CHECK(!activity.idle(true));

    activity.busy(Output::recording); // Starting, then paused or stopping.
    CHECK(!activity.idle(false));
    activity.busy(Output::recording);
    activity.busy(Output::streaming);
    activity.busy(Output::replay);
    activity.busy(Output::camera);
    activity.stopped(Output::recording);
    activity.stopped(Output::streaming);
    activity.stopped(Output::replay);
    CHECK(!activity.idle(false));
    activity.stopped(Output::camera);
    CHECK(activity.idle(false));
    CHECK(!activity.idle(true)); // A frontend output was active at startup.

    activity.exiting();
    activity.loaded();
    activity.busy(Output::recording);
    activity.stopped(Output::recording);
    CHECK(!activity.idle(false));
}
