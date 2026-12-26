// Cycle collection and the thread module. Included by runtime.cpp.
#include <condition_variable>
#include <deque>
#include <unordered_set>

namespace {
// Strong references an object holds: its slots and map/set keys.
// Leaf instances cannot reach a cycle, so the collector does not follow references to them;
// they are freed by their reference counts when their holders are.
template <class F> void eachChild(Object *p, F &&visit) {
    if (p->leaf)
        return;
    for (auto &slot : p->rawSlots)
        if (slot.kind == Slot::Reference && slot.object && !slot.object->leaf)
            visit(slot.object);
    for (auto &slot : p->keys)
        if (slot.kind == Slot::Reference && slot.object && !slot.object->leaf)
            visit(slot.object);
    for (auto &event : p->eventList())
        if (event.handler.object)
            visit(event.handler.object);
}
enum : uint8_t { gcBlack = 0, gcGray = 1, gcWhite = 2 };
// Synchronous trial deletion over the possible roots (Bacon and Rajan). References from
// outside the object graph (variables, frames, native owners) keep trial counts above zero,
// so only unreachable cycles are freed. Must run while no other thread executes Flywheel code.
// `limit` bounds how many possible roots one call examines (gc.step); the rest stay queued.
int64_t collectCycles(size_t limit = std::numeric_limits<size_t>::max()) {
    auto &c = candidates();
    std::vector<Object *> roots;
    {
        std::lock_guard<std::mutex> lock(c.lock);
        auto p = c.head;
        for (; p && roots.size() < limit; p = p->nextCandidate)
            roots.push_back(p);
        c.head = p;
        if (p)
            p->previousCandidate = nullptr;
        for (auto root : roots) {
            root->buffered.store(false);
            root->previousCandidate = root->nextCandidate = nullptr;
        }
        c.count -= roots.size();
    }
    std::vector<Object *> stack, touched;
    auto gray = [&](Object *p) {
        if (p->gcColor == gcGray)
            return;
        p->gcColor = gcGray;
        p->gcCount = static_cast<int64_t>(p->refs.load());
        touched.push_back(p);
        stack.push_back(p);
        while (!stack.empty()) {
            auto s = stack.back();
            stack.pop_back();
            eachChild(s, [&](Object *child) {
                if (child->gcColor != gcGray) {
                    child->gcColor = gcGray;
                    child->gcCount = static_cast<int64_t>(child->refs.load());
                    touched.push_back(child);
                    stack.push_back(child);
                }
                --child->gcCount;
            });
        }
    };
    auto black = [&](Object *p) {
        p->gcColor = gcBlack;
        stack.push_back(p);
        while (!stack.empty()) {
            auto s = stack.back();
            stack.pop_back();
            eachChild(s, [&](Object *child) {
                ++child->gcCount;
                if (child->gcColor != gcBlack) {
                    child->gcColor = gcBlack;
                    stack.push_back(child);
                }
            });
        }
    };
    for (auto p : roots)
        gray(p);
    for (auto root : roots) {
        if (root->gcColor != gcGray)
            continue;
        std::vector<Object *> pending{root};
        while (!pending.empty()) {
            auto s = pending.back();
            pending.pop_back();
            if (s->gcColor != gcGray)
                continue;
            if (s->gcCount > 0)
                black(s);
            else {
                s->gcColor = gcWhite;
                eachChild(s, [&](Object *child) { pending.push_back(child); });
            }
        }
    }
    std::vector<Object *> garbage;
    for (auto root : roots) {
        if (root->gcColor != gcWhite)
            continue;
        std::vector<Object *> pending{root};
        root->gcColor = gcBlack;
        while (!pending.empty()) {
            auto s = pending.back();
            pending.pop_back();
            garbage.push_back(s);
            eachChild(s, [&](Object *child) {
                if (child->gcColor == gcWhite) {
                    child->gcColor = gcBlack;
                    pending.push_back(child);
                }
            });
        }
    }
    for (auto p : touched)
        p->gcColor = gcBlack;
    // Instances with destructors run them first, while the garbage is intact and held. A
    // destructor may break the cycle or keep objects alive, so this round frees nothing else;
    // whatever is still garbage is freed by the next collection, without running them again.
    bool finalizing = false;
    if (anyDestructors)
        for (auto p : garbage)
            if (p->kind == Object::Instance && !p->finalized && destructors().count(p->classId))
                finalizing = true;
    if (finalizing) {
        for (auto p : garbage)
            retain(p);
        for (auto p : garbage)
            if (p->kind == Object::Instance && !p->finalized && destructors().count(p->classId))
                runDestructors(p);
        for (auto p : garbage)
            release(p);
        return 0;
    }
    // Break edges inside the garbage without releasing, then free it. Releasing the remaining
    // edges to live objects follows the ordinary path.
    std::unordered_set<Object *> dead(garbage.begin(), garbage.end());
    for (auto p : garbage) {
        for (auto *slots : {&p->rawSlots, &p->keys})
            for (auto &slot : *slots)
                if (slot.kind == Slot::Reference && dead.count(slot.object))
                    slot.object = nullptr;
        if (p->extra)
            for (auto &event : p->extra->events)
                if (dead.count(event.handler.object))
                event.handler.object = nullptr;
    }
    for (auto p : garbage) {
        if (p->buffered.exchange(false)) {
            std::lock_guard<std::mutex> lock(c.lock);
            unlinkCandidate(c, p);
        }
        delete p;
    }
    c.threshold = std::max<size_t>(c.minimum.load(), c.count.load() * 2);
    return static_cast<int64_t>(garbage.size());
}

// thread module -------------------------------------------------------------------------------
using TaskRunner = void (*)(Object *closure, Object *result);
struct TaskResource : NativeResource {
    std::thread worker;
    Object *closure = nullptr, *result = nullptr, *error = nullptr;
    std::string errorType;
    std::atomic<bool> done{false};
    bool joined = false;
    RaceClock raceStart, raceEnd; // --race: the spawner's past and the task's final clock
    ~TaskResource() override {
        if (worker.joinable())
            worker.join();
        release(closure);
        release(result);
        release(error);
    }
};
struct MutexResource : NativeResource {
    std::mutex mutex;
    RaceClock raceClock; // --race: the past of the last unlock
};
struct ChannelResource : NativeResource {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Slot> items;
    size_t capacity = 0; // 0 is unbounded
    bool closed = false;
    RaceClock raceClock; // --race: the past of every send
};
template <class T> T &resourceOf(Object *p, const char *type) {
    auto resource = p && p->kind == Object::Resource ? dynamic_cast<T *>(p->nativeResource())
                                                     : nullptr;
    if (!resource)
        fail(std::string("expected ") + type, "RuntimeError");
    return *resource;
}
Object *resourceObject(Frame *frame, const char *type, std::unique_ptr<NativeResource> resource) {
    auto object = managed(frame, Object::Resource);
    object->text = type;
    object->more().resource = std::move(resource);
    return object;
}
} // namespace

extern "C" {
int64_t fw_gc_collect() {
    return nativeBoundary([&]() -> int64_t {
        if (activeThreads.load() != 0)
            return 0;
        return collectCycles();
    });
}
int64_t fw_gc_pending() {
    return static_cast<int64_t>(candidates().count.load());
}
// gc.pause / gc.resume: automatic collection at statement boundaries stops while paused
// (calls nest). gc.collect and gc.step still collect.
void fw_gc_pause() {
    ++candidates().paused;
}
void fw_gc_resume() {
    auto &paused = candidates().paused;
    for (auto n = paused.load(); n > 0 && !paused.compare_exchange_weak(n, n - 1);)
        ;
}
int64_t fw_gc_paused() {
    return candidates().paused.load() > 0;
}
// gc.step(seconds): collects in small batches of possible roots until the time is used up or
// none are left, for a bounded pause between frames. Returns the number of objects freed.
int64_t fw_gc_step(double seconds) {
    return nativeBoundary([&]() -> int64_t {
        if (activeThreads.load() != 0)
            return 0;
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::duration<double>(std::max(0.0, seconds));
        int64_t freed = 0;
        auto &c = candidates();
        // Each batch is a complete trial deletion over its roots; the first always runs.
        for (size_t remaining = c.count.load(); remaining > 0;) {
            size_t batch = std::min<size_t>(remaining, 256);
            freed += collectCycles(batch);
            remaining -= batch;
            if (errorPending || std::chrono::steady_clock::now() >= deadline)
                break;
        }
        return freed;
    });
}
// gc.threshold(n): how many possible roots accumulate before an automatic collection.
int64_t fw_gc_threshold(int64_t roots) {
    auto &c = candidates();
    auto previous = static_cast<int64_t>(c.minimum.load());
    if (roots > 0) {
        c.minimum = static_cast<size_t>(roots);
        c.threshold = static_cast<size_t>(roots);
    }
    return previous;
}
// Runs `runner(closure, result)` on a new thread. Errors raised there are kept and re-raised by
// join.
Object *fw_thread_spawn(Frame *frame, Object *closure, TaskRunner runner) {
    return nativeBoundary([&] {
        auto task = std::make_unique<TaskResource>();
        auto state = task.get();
        retain(closure);
        state->closure = closure;
        state->result = new Object(Object::Box);
        state->result->slots().resize(1);
        auto object = resourceObject(frame, "thread.task", std::move(task));
#ifdef __EMSCRIPTEN__
        // flywheel --web has one thread: the task runs to completion now, and join returns its
        // result or re-raises its error, as with a thread that finished at once.
        runner(state->closure, state->result);
        if (pendingError.value) {
            state->errorType = pendingError.type;
            state->error = pendingError.value;
            retain(state->error);
            pendingError.clear();
        }
        state->done = true;
        return object;
#endif
        ++activeThreads;
        raceRelease(state->raceStart);
        try {
            state->worker = std::thread([state, runner] {
                guardStack();
                raceAcquire(state->raceStart);
                runner(state->closure, state->result);
                raceRelease(state->raceEnd);
                if (pendingError.value) {
                    state->errorType = pendingError.type;
                    state->error = pendingError.value;
                    retain(state->error);
                    pendingError.clear();
                }
                borrowedValues().clear();
                state->done = true;
                --activeThreads;
            });
        } catch (...) {
            --activeThreads;
            throw;
        }
        return object;
    });
}
// `spawn call` as a statement: nobody joins the task, so the runtime keeps it and joins it when
// the program ends (fw_thread_wait_all), reporting an error the call raised.
std::mutex detachedMutex;
std::vector<Object *> detachedTasks;
void fw_thread_detach(Object *task) {
    retain(task);
    std::lock_guard<std::mutex> lock(detachedMutex);
    detachedTasks.push_back(task);
}
void fw_thread_wait_all() {
    for (;;) {
        std::vector<Object *> tasks;
        {
            std::lock_guard<std::mutex> lock(detachedMutex);
            tasks.swap(detachedTasks);
        }
        if (tasks.empty())
            return;
        for (auto object : tasks) {
            auto &task = *static_cast<TaskResource *>(object->nativeResource());
            if (task.worker.joinable())
                task.worker.join();
            if (task.error) {
                bool hasMessage = true;
                auto text = thrownText(task.error, &hasMessage);
                std::cerr << "Flywheel runtime error in a spawned task: " << shownErrorType(task.errorType)
                          << ": " << (text.empty() ? "exception" : text) << '\n'
                          << fw::diag::learnMore(errorDocs(task.errorType, task.error, text),
                                                 fw::diag::color());
            }
            release(object);
        }
    }
}
// Waits for the task and returns its result box, or re-raises the task's error.
Object *fw_thread_join(Frame *frame, Object *taskObject) {
    return nativeBoundary([&]() -> Object * {
        auto &task = resourceOf<TaskResource>(taskObject, "thread.task");
        if (task.worker.joinable()) {
            if (task.worker.get_id() == std::this_thread::get_id())
                fail("a task cannot join itself", "RuntimeError");
            task.worker.join();
        }
        raceAcquire(task.raceEnd);
        if (task.error) {
            pendingError.set(task.errorType, task.error);
            return nullptr;
        }
        retain(task.result);
        return own(frame, task.result);
    });
}
int64_t fw_thread_done(Object *taskObject) {
    return nativeBoundary(
        [&]() -> int64_t { return resourceOf<TaskResource>(taskObject, "thread.task").done.load(); });
}
int64_t fw_thread_cores() {
    return std::max<int64_t>(1, static_cast<int64_t>(std::thread::hardware_concurrency()));
}
Object *fw_thread_mutex(Frame *frame) {
    return nativeBoundary(
        [&] { return resourceObject(frame, "thread.mutex", std::make_unique<MutexResource>()); });
}
// 0 lock, 1 unlock, 2 try_lock
int64_t fw_mutex_operation(Object *mutexObject, int64_t operation) {
    return nativeBoundary([&]() -> int64_t {
        auto &resource = resourceOf<MutexResource>(mutexObject, "thread.mutex");
        auto &m = resource.mutex;
        if (operation == 0) {
            m.lock();
            raceAcquire(resource.raceClock);
        } else if (operation == 1) {
            raceRelease(resource.raceClock);
            m.unlock();
        } else {
            if (!m.try_lock())
                return 0;
            raceAcquire(resource.raceClock);
        }
        return 1;
    });
}
Object *fw_channel_new(Frame *frame, int64_t capacity) {
    return nativeBoundary([&] {
        if (capacity < 0)
            fail("channel capacity must be non-negative", "RuntimeError");
        auto channel = std::make_unique<ChannelResource>();
        channel->capacity = static_cast<size_t>(capacity);
        return resourceObject(frame, "thread.channel", std::move(channel));
    });
}
// Sends the value in slot 0 of `box`, waiting while a bounded channel is full.
void fw_channel_send(Object *channelObject, Object *box) {
    nativeBoundary([&] {
        auto &channel = resourceOf<ChannelResource>(channelObject, "thread.channel");
        std::unique_lock<std::mutex> lock(channel.mutex);
#ifdef __EMSCRIPTEN__
        // One thread: nothing could ever make room, so waiting would hang the page.
        if (!channel.closed && channel.capacity && channel.items.size() >= channel.capacity)
            fail("send on a full channel would wait forever: a --web program has no other "
                 "threads to receive",
                 "RuntimeError");
#endif
        channel.changed.wait(lock, [&] {
            return channel.closed || !channel.capacity || channel.items.size() < channel.capacity;
        });
        if (channel.closed)
            fail("send on a closed channel", "RuntimeError");
        channel.items.push_back(box->slots().at(0));
        raceRelease(channel.raceClock);
        channel.changed.notify_all();
    });
}
// Returns a one-slot box holding the next value; null when the channel is closed and drained,
// or (wait == 0) when nothing is available.
Object *fw_channel_receive(Frame *frame, Object *channelObject, int64_t wait) {
    return nativeBoundary([&]() -> Object * {
        auto &channel = resourceOf<ChannelResource>(channelObject, "thread.channel");
        std::unique_lock<std::mutex> lock(channel.mutex);
#ifdef __EMSCRIPTEN__
        if (wait && !channel.closed && channel.items.empty())
            fail("receive on an empty channel would wait forever: a --web program has no other "
                 "threads to send",
                 "RuntimeError");
#endif
        if (wait)
            channel.changed.wait(lock, [&] { return channel.closed || !channel.items.empty(); });
        if (channel.items.empty())
            return nullptr;
        raceAcquire(channel.raceClock);
        auto box = managed(frame, Object::Box);
        box->slots().push_back(std::move(channel.items.front()));
        channel.items.pop_front();
        channel.changed.notify_all();
        return box;
    });
}
void fw_channel_close(Object *channelObject) {
    nativeBoundary([&] {
        auto &channel = resourceOf<ChannelResource>(channelObject, "thread.channel");
        std::lock_guard<std::mutex> lock(channel.mutex);
        channel.closed = true;
        channel.changed.notify_all();
    });
}
}
