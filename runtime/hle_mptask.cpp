// coreinit's multiprocessor tasks. The queue and task records live in guest memory.
#include "runtime.h"
#include <algorithm>
#include <cstddef>

namespace {

enum TaskState : uint32_t {
    TaskInitialized = 1,
    TaskReady = 2,
    TaskRunning = 4,
    TaskFinished = 8,
};
enum QueueState : uint32_t {
    QueueInitialized = 1,
    QueueReady = 2,
    QueueStopping = 4,
    QueueStopped = 8,
    QueueFinished = 16,
};

struct Task {
    be32 self, queue, state, function, arg1, arg2, result, core;
    be32 duration_high, duration_low, user_data;
};
static_assert(sizeof(Task) == 0x2c);

struct Queue {
    be32 self, state, tasks, ready, running, reserved_14, finished;
    be32 reserved_1c[2];
    be32 next;
    be32 reserved_28[2];
    be32 size, reserved_34, buffer, capacity;
    // Host calls are serialized by the runtime lock.
    be32 guest_spinlock[4];
};
static_assert(offsetof(Queue, next) == 0x24 && offsetof(Queue, buffer) == 0x38);
static_assert(sizeof(Queue) == 0x50);

struct QueueInfo {
    be32 state, tasks, ready, running, finished;
};

Task &task_at(const Queue &queue, uint32_t index) { return *host<Task>(ld32(queue.buffer + index * sizeof(be32))); }

void reset_task(Task &task, TaskState state) {
    task.state = state;
    task.result = 0;
    task.core = 3;
    task.duration_high = 0;
    task.duration_low = 0;
}

} // namespace

HLE(MPInitTaskQ) {
    auto &queue = *host<Queue>(ARG(0));
    queue = {};
    queue.self = ARG(0);
    queue.state = QueueInitialized;
    queue.buffer = ARG(1);
    queue.capacity = ARG(2);
}

// The caller owns the queue record and buffer.
HLE_UNLOCKED(MPTermTaskQ) { RETURN(1); }

HLE(MPInitTask) {
    auto &task = *host<Task>(ARG(0));
    task.self = ARG(0);
    task.queue = 0;
    task.function = ARG(1);
    task.arg1 = ARG(2);
    task.arg2 = ARG(3);
    task.user_data = 0;
    reset_task(task, TaskInitialized);
}

HLE(MPEnqueTask) {
    auto &queue = *host<Queue>(ARG(0));
    auto &task = *host<Task>(ARG(1));
    if (task.state != TaskInitialized || queue.size >= queue.capacity || queue.state < QueueInitialized ||
        queue.state > QueueFinished)
        RETURN(0);

    st32(queue.buffer + queue.size * sizeof(be32), ARG(1));
    queue.size = queue.size + 1;
    queue.tasks = queue.tasks + 1;
    queue.ready = queue.ready + 1;
    task.queue = ARG(0);
    task.state = TaskReady;
    if (queue.state == QueueFinished) {
        queue.state = QueueReady;
        sched_notify(&queue);
    }
    RETURN(1);
}

HLE(MPStartTaskQ) {
    auto &queue = *host<Queue>(ARG(0));
    if (queue.state != QueueInitialized && queue.state != QueueStopped) RETURN(0);
    queue.state = QueueReady;
    sched_notify(&queue);
    RETURN(1);
}

HLE(MPStopTaskQ) {
    auto &queue = *host<Queue>(ARG(0));
    if (queue.state != QueueReady) RETURN(0);
    queue.state = queue.running ? QueueStopping : QueueStopped;
    sched_notify(&queue);
    RETURN(1);
}

HLE(MPResetTaskQ) {
    auto &queue = *host<Queue>(ARG(0));
    if (queue.state != QueueFinished && queue.state != QueueStopped) RETURN(0);
    for (uint32_t i = 0; i < queue.size; ++i) reset_task(task_at(queue, i), TaskReady);
    queue.tasks = queue.size;
    queue.ready = queue.size;
    queue.running = 0;
    queue.finished = 0;
    queue.next = 0;
    queue.state = QueueInitialized;
    sched_notify(&queue);
    RETURN(1);
}

HLE(MPGetTaskQInfo) {
    const auto &queue = *host<Queue>(ARG(0));
    *host<QueueInfo>(ARG(1)) = {queue.state, queue.tasks, queue.ready, queue.running, queue.finished};
    RETURN(1);
}

HLE(MPWaitTaskQ) {
    const auto &queue = *host<Queue>(ARG(0));
    uint32_t mask = ARG(1);
    while (!(queue.state & mask)) sched_wait(&queue);
    RETURN(1);
}

HLE(MPRunTasksFromTaskQ) {
    auto &queue = *host<Queue>(ARG(0));
    uint32_t batch_size = ARG(1);
    bool ran = false;
    while (queue.state == QueueReady) {
        uint32_t first = queue.next;
        uint32_t count = std::min(batch_size, queue.size - first);
        if (!count) break;

        // Claim a batch before releasing the lock so another worker cannot take the same tasks.
        uint32_t end = first + count;
        queue.next = end;
        queue.ready = queue.ready - count;
        queue.running = queue.running + count;
        uint32_t buffer = queue.buffer;
        for (uint32_t i = first; i < end; ++i) {
            auto &task = task_at(queue, i);
            task.state = TaskRunning;
            task.core = c->core;
        }
        sched_leave();
        for (uint32_t i = first; i < end; ++i) {
            auto &task = *host<Task>(ld32(buffer + i * sizeof(be32)));
            uint32_t function = task.function, arg1 = task.arg1, arg2 = task.arg2;
            uint64_t begin = os_ticks();
            uint32_t result = guest_call(c, function, arg1, arg2);
            uint64_t duration = os_ticks() - begin;
            task.result = result;
            task.duration_high = duration >> 32;
            task.duration_low = (uint32_t)duration;
            task.state = TaskFinished;
        }
        sched_enter();
        ran = true;
        queue.running = queue.running - count;
        queue.finished = queue.finished + count;
        if (queue.finished == queue.tasks) {
            queue.state = QueueFinished;
            sched_notify(&queue);
        } else if (queue.state == QueueStopping && !queue.running) {
            queue.state = QueueStopped;
            sched_notify(&queue);
        }
    }
    RETURN(ran);
}
