// Read-only Homebrew guard. Homebrew owns the normal quit and successful-upgrade reopen.
#import <AppKit/AppKit.h>
#include "output_lock.hpp"
#include "upgrade_gate.hpp"
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

namespace {
using fr::upgrade::Gate;
using State = Gate::State;

// Launch Services can lose sight of a process before it finishes exiting,
// or return an empty list outside the GUI session. Cross-check same-user
// processes using only the OBS executable name and PID. Never log the list.
bool consistent(pid_t expected)
{
    int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, static_cast<int>(geteuid())};
    size_t bytes = 0;
    if (sysctl(query, 4, nullptr, &bytes, nullptr, 0) || !bytes)
        return false;
    std::vector<kinfo_proc> entries(bytes / sizeof(kinfo_proc) + 16);
    bytes = entries.size() * sizeof(kinfo_proc);
    if (sysctl(query, 4, entries.data(), &bytes, nullptr, 0) || !bytes || bytes % sizeof(kinfo_proc))
        return false;
    bool found = false;
    for (size_t i = 0; i < bytes / sizeof(kinfo_proc); ++i) {
        const auto &p = entries[i].kp_proc;
        if (p.p_stat == SZOMB || std::strcmp(p.p_comm, "OBS"))
            continue;
        if (p.p_pid != expected)
            return false;
        found = true;
    }
    return found == (expected > 0);
}

State observe(pid_t &pid)
{
    auto apps = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.obsproject.obs-studio"];
    pid = -1;
    if (!apps || apps.count > 1)
        return State::unknown;
    if (apps.count == 0)
        return consistent(-1) ? State::closed : State::unknown;
    NSRunningApplication *app = apps.firstObject;
    pid = app.processIdentifier;
    if (!app.finishedLaunching || app.terminated || pid <= 0 || !consistent(pid) || !fr::upgrade::fresh_idle_for(pid))
        return State::unknown;
    return State::idle;
}
} // namespace

int main(int argc, const char *argv[])
{
    if (argc != 2 || (std::strcmp(argv[1], "wait") && std::strcmp(argv[1], "verify")) || !geteuid())
        return 2;
    const bool verify = std::strcmp(argv[1], "verify") == 0;
    Gate gate(verify);
    const char *previous = nullptr;
    for (;;) {
        @autoreleasepool {
            pid_t pid;
            State state = observe(pid);
            if (gate.ready(state, pid))
                return 0;
            const bool idle = state == State::idle;
            const char *message = verify
                ? "OBS is still running. Close OBS when ready to continue, or press Ctrl-C to cancel."
                : idle ? "Confirming OBS is idle. Do not start a new output during upgrade."
                       : "Waiting for OBS outputs to stop or status to become known. You can close OBS manually.";
            if (previous != message) {
                std::puts(message);
                std::fflush(stdout);
                previous = message;
            }
            // NSRunningApplication refreshes as the main run loop runs.
            const auto next = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:2.0]];
            std::this_thread::sleep_until(next); // A run loop without sources can return immediately.
        }
    }
}
