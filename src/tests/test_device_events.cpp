// Device events (src/systems/microsoft/xbox/device_events.hpp): the queue commits events in
// order of due time, only once due, waits for reserved events still being
// worked on, wakes the CPU thread's run loop for events published already
// due, and device workers run jobs in order, threaded or inline.

#include "systems/microsoft/xbox/device_events.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace systems::xbox;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

std::vector<uint64_t> g_log;
void log_arg(void*, uint64_t arg) { g_log.push_back(arg); }

void test_order() {
    DeviceEventQueue q;
    g_log.clear();
    q.post(30, log_arg, nullptr, 3);
    q.post(10, log_arg, nullptr, 1);
    q.post(20, log_arg, nullptr, 2);
    q.post(10, log_arg, nullptr, 11);   // same due time: after the first
    check(!q.has_due(9), "nothing due before the first due time");
    q.commit(9);
    check(g_log.empty(), "commit before the due time commits nothing");
    check(q.has_due(10), "due at its due time");
    q.commit(20);
    check(g_log == std::vector<uint64_t>({1, 11, 2}), "due events in order of due time, ties in order");
    q.commit(100);
    check(g_log == std::vector<uint64_t>({1, 11, 2, 3}), "the rest later");
    check(q.size() == 0 && !q.has_due(~0ull - 1), "queue empty afterwards");
}

struct Reentrant { DeviceEventQueue* q; };
void post_more(void* user, uint64_t arg) {
    g_log.push_back(arg);
    auto* r = static_cast<Reentrant*>(user);
    if (arg < 3) {
        r->q->post(5, post_more, user, arg + 1);   // due: committed in the same pass
        r->q->commit(5);                            // re-entrant: returns at once
    }
}

void test_reentrant() {
    DeviceEventQueue q;
    Reentrant r{&q};
    g_log.clear();
    q.post(5, post_more, &r, 1);
    q.commit(5);
    check(g_log == std::vector<uint64_t>({1, 2, 3}), "a commit may post events that are then committed");
}

struct Shared { std::atomic<bool> started{false}; uint32_t data = 0; uint32_t seen = 0; };
void read_data(void* user, uint64_t) {
    auto* s = static_cast<Shared*>(user);
    s->seen = s->data;
}

void test_reserve_waits() {
    DeviceEventQueue q;
    Shared s;
    const uint64_t t = q.reserve(100, read_data, &s);
    q.commit(99);   // not due: no wait
    check(s.seen == 0, "a reserved event is not committed before it is due");
    std::thread th([&] {
        s.started = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        s.data = 0x1234;                 // the work, then publish
        q.publish(t);
    });
    while (!s.started) std::this_thread::yield();
    q.commit(100);   // due: waits for the publish
    th.join();
    check(s.seen == 0x1234, "commit at the due time waits for the work and sees its writes");
}

struct Wake { std::atomic<int> calls{0}; };
void test_wake() {
    DeviceEventQueue q;
    Wake w;
    q.set_wake([](void* u) { static_cast<Wake*>(u)->calls++; }, &w);
    g_log.clear();
    q.commit(50);                         // device time is now 50
    q.post(60, log_arg, nullptr, 1);      // not yet due: no wake
    check(w.calls == 0, "no wake for an event not yet due");
    std::thread th([&] { q.post(50, log_arg, nullptr, 2); });   // already due
    th.join();
    check(w.calls == 1, "wake for an event published already due");
    const uint64_t t = q.reserve(40, log_arg, nullptr, 3);
    q.publish(t);
    check(w.calls == 2, "wake when a reserved event is published after its due time");
    q.commit(50);
    check(g_log == std::vector<uint64_t>({3, 2}), "both committed, in order of due time");
}

void test_worker(bool threaded) {
    DeviceWorker w("test");
    w.start(threaded);
    check(w.threaded() == threaded, threaded ? "worker: threaded" : "worker: inline");
    std::vector<int> order;
    const std::thread::id cpu = std::this_thread::get_id();
    bool other_thread = false;
    for (int i = 0; i < 100; ++i)
        w.submit([&, i] {
            order.push_back(i);
            if (std::this_thread::get_id() != cpu) other_thread = true;
        });
    w.wait_idle();
    bool in_order = order.size() == 100;
    for (int i = 0; in_order && i < 100; ++i) in_order = order[i] == i;
    check(in_order, "worker: jobs run in order, all done after wait_idle");
    // (Threaded, wait_idle() may run jobs the worker has not started.)
    if (!threaded) check(!other_thread, "worker: inline jobs on the caller's thread");
    if (threaded) {
        std::atomic<bool> started{false};
        std::thread::id ran_on;
        w.submit([&] { ran_on = std::this_thread::get_id(); started = true; });
        while (!started) std::this_thread::yield();
        w.wait_idle();
        check(ran_on != cpu, "worker: a job the caller does not wait for runs on the worker thread");
    }
    check(!w.busy(), "worker: idle afterwards");
    w.stop();
    check(!w.threaded(), "worker: stopped");
}

// help(): a thread about to wait runs jobs the worker has not started; jobs
// still run once each, one at a time, in order.  And a reserved event's help
// function runs before the commit waits.
void test_help() {
    DeviceWorker w("test");
    w.start(true);
    std::vector<int> order;
    std::atomic<int> running{0};
    bool overlap = false;
    for (int i = 0; i < 2000; ++i) {
        w.submit([&, i] {
            if (running.fetch_add(1) != 0) overlap = true;
            order.push_back(i);
            running.fetch_sub(1);
        });
        if (i % 3 == 0) w.help();
    }
    w.wait_idle();
    bool in_order = order.size() == 2000;
    for (int i = 0; in_order && i < 2000; ++i) in_order = order[i] == i;
    check(in_order && !overlap, "help: jobs once each, in order, never two at once");
    check(w.helped() <= 2000, "help: counted");

    DeviceEventQueue q;
    struct H { DeviceEventQueue* q; uint64_t t = 0; int helps = 0; } h{&q};
    g_log.clear();
    h.t = q.reserve(10, log_arg, nullptr, 7, [](void* u) {
        auto* h = static_cast<H*>(u);
        ++h->helps;
        h->q->publish(h->t);    // the work, done by the helper
    }, &h);
    q.commit(10);
    check(h.helps == 1 && g_log == std::vector<uint64_t>({7}), "help: called before the commit waits");
    w.stop();
}

// The run loop commits events published by another thread at a trace
// boundary: a guest polling loop ends once the commit writes what it polls.
struct RunLoopCtx { Executor* exec; std::thread::id cpu; bool on_cpu = false; int commits = 0; };
DeviceEventQueue* g_q = nullptr;
DeviceTime g_now = 0;

void test_run_loop() {
    auto e = make_test_executor();
    if (!e->init()) { std::printf("init failed\n"); std::exit(1); }
    e->ctx.gp[GP_ESP] = 0x8000;
    // l: mov eax, [0x3000] ; test eax, eax ; jz l ; hlt
    const uint8_t code[] = { 0xA1, 0x00, 0x30, 0x00, 0x00, 0x85, 0xC0, 0x74, 0xF7, 0xF4 };
    e->load_guest(0x1000, code, sizeof code);

    DeviceEventQueue q;
    RunLoopCtx c{e.get(), std::this_thread::get_id()};
    g_q = &q;
    g_now = 7;
    q.set_wake([](void* u) { static_cast<Executor*>(u)->signal_device_events(); }, e.get());
    e->device_commit_fn = [](void* u) {
        auto* c = static_cast<RunLoopCtx*>(u);
        ++c->commits;
        g_q->commit(g_now);
    };
    e->device_commit_user = &c;
    q.commit(g_now);   // device time 7

    std::thread th([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        q.post(5, [](void* u, uint64_t) {
            auto* c = static_cast<RunLoopCtx*>(u);
            c->on_cpu = std::this_thread::get_id() == c->cpu;
            const uint32_t one = 1;
            std::memcpy(c->exec->ram + 0x3000, &one, 4);
        }, &c);
    });
    const RunExit why = e->run(0x1000, 2'000'000'000ull);
    th.join();
    check(why == RunExit::halted && e->ctx.gp[GP_EAX] == 1, "run loop: the polling loop saw the committed write");
    check(c.on_cpu && c.commits >= 1, "run loop: committed on the CPU thread");
    e->destroy();
}

} // namespace

int main() {
    test_order();
    test_reentrant();
    test_reserve_waits();
    test_wake();
    test_worker(false);
    test_worker(true);
    test_help();
    test_run_loop();
    std::printf("test_device_events: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
