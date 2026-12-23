// AC-059: query the kernel from another process, including abrupt loss of the publisher.
#include "../mac/output_lock.hpp"
#include <cstdlib>
#include <initializer_list>
#include <sys/wait.h>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using namespace fr::upgrade;

int main()
{
    int command[2], reply[2];
    CHECK(pipe(command) == 0 && pipe(reply) == 0);
    const auto child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(command[1]);
        close(reply[0]);
        OutputLock lock;
        char action;
        while (read(command[0], &action, 1) == 1) {
            if (action == 'x') _exit(0); // No destructor.
            if (action == 'c') lock.close();
            else lock.publish(action != 'b');
            CHECK(!fresh_idle_for(getpid()));
            CHECK(write(reply[1], &action, 1) == 1);
            if (action == 'c' || action == 's') continue; // Closed or stalled after publishing idle.
            for (int i = 0; i < 2000 && !lock.requested(); ++i) usleep(1000);
            CHECK(lock.requested());
            lock.publish(action == 'i'); // 'm' missed STARTED, current state is active.
            while (lock.requested()) usleep(1000);
            CHECK(write(reply[1], &action, 1) == 1);
        }
        _exit(1);
    }
    close(command[0]);
    close(reply[1]);
    CHECK(!fresh_idle_for(-1) && !fresh_idle_for(0) && !fresh_idle_for(child));
    for (char action : {'b', 'i', 'm', 's', 'b', 'i', 'c', 'i'}) {
        CHECK(write(command[1], &action, 1) == 1);
        char ack;
        CHECK(read(reply[0], &ack, 1) == 1 && action == ack);
        CHECK(fresh_idle_for(child) == (action == 'i'));
        CHECK(!fresh_idle_for(getpid()));
        if (action != 'c' && action != 's')
            CHECK(read(reply[0], &ack, 1) == 1 && action == ack);
    }
    CHECK(write(command[1], "x", 1) == 1);
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!fresh_idle_for(child));
}
