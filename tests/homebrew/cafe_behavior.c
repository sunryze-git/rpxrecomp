// Measures Cafe OS behavior a title can observe: scheduling, wake order, timers, GamePad samples, file reads.
// It judges nothing. Each line is `CAFE <test> key=value ...` with times in nanoseconds, and
// tests/behavior/compare.py checks a run against recorded console runs. It writes no files.
// It reads /vol/external01/cafe-behavior/data.bin, or /vol/content/data.bin: 46 MiB or more of random bytes.
// A failed call or a wait past its limit prints `CAFE error` and skips the tests that are left.
#include <coreinit/alarm.h>
#include <coreinit/core.h>
#include <coreinit/event.h>
#include <coreinit/filesystem.h>
#include <coreinit/messagequeue.h>
#include <coreinit/mutex.h>
#include <coreinit/semaphore.h>
#include <coreinit/systeminfo.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/event.h>
#include <malloc.h>
#include <sndcore2/core.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#define LOG(...) WHBLogPrintf("CAFE " __VA_ARGS__)
#define STACK 0x8000
#define SUBJECT_CORE 2 // main runs on core 1
#define MAX_SAMPLES 1024

// The time base, read without a call so that a spinning thread stays in its own code.
static inline uint32_t now(void) {
    uint32_t t;
    __asm__ volatile("mftb %0" : "=r"(t));
    return t;
}
static uint32_t to_ns(uint32_t ticks) {
    const uint64_t ns = OSTicksToNanoseconds((uint64_t)ticks);
    return ns < UINT32_MAX ? (uint32_t)ns : UINT32_MAX; // 4.3 s
}
static uint32_t us(uint32_t n) { return (uint32_t)OSMicrosecondsToTicks(n); }
static void spin(uint32_t ticks) {
    for (uint32_t start = now(); now() - start < ticks;) {}
}
static void sleep_us(uint32_t n) { OSSleepTicks(OSMicrosecondsToTicks(n)); }

static bool failed;
static void fail(const char *what, int value) {
    if (!failed) LOG("error %s=%d", what, value);
    failed = true;
}
// Checks a condition at an interval for up to 10 seconds. A thread or callback that never comes must not hang the
// console.
#define TIMEOUT ((uint32_t)OSSecondsToTicks(10))
#define UNTIL_EVERY(interval, condition, what)                                    \
    do {                                                                          \
        for (uint32_t since = now(); !failed && !(condition); sleep_us(interval)) \
            if (now() - since > TIMEOUT) fail("timeout_" what, 1);                \
    } while (0)
#define UNTIL(condition, what) UNTIL_EVERY(100, condition, what)

typedef struct {
    OSThread thread;
    uint8_t stack[STACK] __attribute__((aligned(16)));
} Worker;
static Worker workers[4];

static void create(int n, int core, int priority, OSThreadEntryPointFn entry) {
    memset(&workers[n].thread, 0, sizeof(OSThread));
    if (failed) return;
    if (!OSCreateThread(&workers[n].thread, entry, n, NULL, workers[n].stack + STACK, STACK, priority, 1 << core))
        fail("create", n);
}
static void resume(int n) {
    if (!failed) OSResumeThread(&workers[n].thread);
}
static void join(int n) {
    UNTIL(OSIsThreadTerminated(&workers[n].thread), "join");
    if (!failed) OSJoinThread(&workers[n].thread, NULL);
}
static bool waiting(int n) { return *(volatile OSThreadState *)&workers[n].thread.state == OS_THREAD_STATE_WAITING; }

static uint32_t samples[MAX_SAMPLES];
static int by_value(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
// Sorts samples, which are in ticks.
static void report(const char *name, int count) {
    qsort(samples, count, sizeof *samples, by_value);
    LOG("%s count=%d min_ns=%u median_ns=%u p99_ns=%u max_ns=%u", name, count, to_ns(samples[0]),
        to_ns(samples[count / 2]), to_ns(samples[count * 99 / 100]), to_ns(samples[count - 1]));
}

// --- Preemption: a busy thread of priority 20, and one of priority 10 made ready on its core ------

enum { FROM_ITSELF, FROM_ALARM, FROM_OTHER_CORE };
static OSEvent wake;
static OSAlarm alarm;
static int wake_source;
static _Atomic uint32_t signaled, woken, busy_end;
static atomic_bool busy;

static void signal_wake(void) {
    signaled = now();
    OSSignalEvent(&wake);
}
static void alarm_wake(OSAlarm *a, OSContext *context) {
    (void)a, (void)context;
    signal_wake();
}
static int busy_thread(int argc, const char **argv) {
    (void)argc, (void)argv;
    if (wake_source == FROM_ALARM) {
        OSCreateAlarm(&alarm);
        OSSetAlarm(&alarm, OSMillisecondsToTicks(10), alarm_wake);
    }
    busy = true;
    spin(us(20000));
    if (wake_source == FROM_ITSELF) signal_wake();
    spin(us(20000));
    busy_end = now();
    return 0;
}
static int woken_thread(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSWaitEvent(&wake);
    woken = now();
    return 0;
}
static void preemption(const char *name, int source) {
    wake_source = source;
    busy = false;
    OSInitEvent(&wake, FALSE, OS_EVENT_MODE_AUTO);
    create(0, SUBJECT_CORE, 10, woken_thread);
    create(1, SUBJECT_CORE, 20, busy_thread);
    resume(0);
    UNTIL(waiting(0), "wait");
    resume(1);
    if (source == FROM_OTHER_CORE) {
        UNTIL(busy, "busy");
        spin(us(5000));
        signal_wake();
    }
    join(0);
    join(1);
    if (failed) return;
    LOG("%s preempts=%d latency_ns=%u", name, (int32_t)(busy_end - woken) > 0, to_ns(woken - signaled));
}

// --- Equal priorities: whether two busy threads of one core take turns -----------------------------

static atomic_int last_runner;
static uint32_t turns[2]; // one count for each thread, so that no update gets lost

static int sharing_thread(int argc, const char **argv) {
    (void)argv;
    const uint32_t ticks = us(60000);
    for (uint32_t start = now(); now() - start < ticks;)
        if (last_runner != argc) {
            last_runner = argc;
            turns[argc]++;
        }
    return 0;
}
static void equal_priority(const char *name, uint32_t quantum) {
    last_runner = -1;
    turns[0] = turns[1] = 0;
    for (int n = 0; n < 2; n++) {
        create(n, SUBJECT_CORE, 16, sharing_thread);
        if (!failed && quantum && !OSSetThreadRunQuantum(&workers[n].thread, quantum)) fail("quantum", quantum);
    }
    resume(0);
    resume(1);
    join(0);
    join(1);
    if (failed) return;
    const uint32_t switches = turns[0] + turns[1];
    // Without time slices the core changes hands twice, and once more when another thread interrupts.
    LOG("%s quantum=%u takes_turns=%d switches=%u", name, quantum, switches > 5, switches);
}

// --- Wake order: A, B, C and D wait in this order with priorities 20, 12, 16 and 12 ----------------

enum { EVENT_AUTO, EVENT_MANUAL, SEMAPHORE, MUTEX, QUEUE };
static int object;
static OSSemaphore semaphore;
static OSMutex mutex;
static OSMessageQueue queue;
static OSMessage messages[4];
static char order[5];
static atomic_int ordered;

static void arrive(char who) {
    const int place = ordered;
    if (place < 4) order[place] = who;
    ordered = place + 1;
}
static int ordered_thread(int argc, const char **argv) {
    (void)argv;
    OSMessage message;
    switch (object) {
    case EVENT_AUTO:
    case EVENT_MANUAL: OSWaitEvent(&wake); break;
    case SEMAPHORE: OSWaitSemaphore(&semaphore); break;
    case MUTEX: OSLockMutex(&mutex); break;
    case QUEUE: OSReceiveMessage(&queue, &message, OS_MESSAGE_FLAGS_BLOCKING); break;
    }
    arrive('A' + argc);
    if (object == MUTEX) OSUnlockMutex(&mutex);
    return 0;
}
static void wake_order(const char *name, int kind) {
    static const int priorities[4] = {20, 12, 16, 12};
    object = kind;
    ordered = 0;
    memset(order, 0, sizeof order);
    OSInitEvent(&wake, FALSE, kind == EVENT_MANUAL ? OS_EVENT_MODE_MANUAL : OS_EVENT_MODE_AUTO);
    OSInitSemaphore(&semaphore, 0);
    OSInitMutex(&mutex);
    OSInitMessageQueue(&queue, messages, 4);
    OSLockMutex(&mutex);
    for (int n = 0; n < 4; n++) {
        create(n, SUBJECT_CORE, priorities[n], ordered_thread);
        resume(n);
        UNTIL(waiting(n), "wait");
    }
    const int early = ordered;
    if (kind == EVENT_MANUAL) OSSignalEvent(&wake);
    for (int n = 0; n < 4; n++) {
        OSMessage message = {0};
        if (kind == EVENT_AUTO) OSSignalEvent(&wake);
        if (kind == SEMAPHORE) OSSignalSemaphore(&semaphore);
        if (kind == QUEUE) OSSendMessage(&queue, &message, OS_MESSAGE_FLAGS_NONE);
        // An event does not count signals, so the next one waits for the thread that this one woke.
        if (kind != MUTEX) UNTIL(ordered > n, "wake");
    }
    OSUnlockMutex(&mutex);
    for (int n = 0; n < 4; n++) join(n);
    if (failed) return;
    LOG("%s order=%s early=%d", name, order, early);
}

// --- Waking a thread of an idle core from another one, which goes on running ------------------------

#define WAKES 200
enum { RESUME = QUEUE + 1 };
static atomic_bool started;

static int idle_core_thread(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSMessage message;
    for (int n = 0; n < WAKES; n++) {
        switch (object) {
        case EVENT_AUTO: OSWaitEvent(&wake); break;
        case SEMAPHORE: OSWaitSemaphore(&semaphore); break;
        case QUEUE: OSReceiveMessage(&queue, &message, OS_MESSAGE_FLAGS_BLOCKING); break;
        case RESUME: OSSuspendThread(OSGetCurrentThread()); break;
        }
        woken = now();
        started = true;
    }
    return 0;
}
static bool parked(void) { return object == RESUME ? OSIsThreadSuspended(&workers[0].thread) : waiting(0); }
// The spread is of the time from just before the call to the woken thread's first look at the clock after its own call
// returned. call_ns is the median time of the waker's call. before_return counts the wakes in which the woken thread
// looked at the clock before the waker did after its call. An interrupt between the two can add to it.
// Nothing of this program runs on the woken core meanwhile, but the system may. The waker stays busy for up to 10 ms.
// A later start may mean that the thread only ran because the waker went to sleep.
static void wake_idle_core(const char *name, int kind) {
    static uint32_t calls[WAKES];
    OSMessage message = {0};
    int before_return = 0;
    if (OSGetCoreId() == SUBJECT_CORE) {
        fail("waker_core", SUBJECT_CORE);
        return;
    }
    object = kind;
    OSInitEvent(&wake, FALSE, OS_EVENT_MODE_AUTO);
    OSInitSemaphore(&semaphore, 0);
    OSInitMessageQueue(&queue, messages, 4);
    create(0, SUBJECT_CORE, 16, idle_core_thread);
    resume(0);
    for (int n = 0; n < WAKES && !failed; n++) {
        started = false;
        UNTIL(parked(), "park");
        sleep_us(200); // time for the core to go idle
        const uint32_t start = now();
        switch (kind) {
        case EVENT_AUTO: OSSignalEvent(&wake); break;
        case SEMAPHORE: OSSignalSemaphore(&semaphore); break;
        case QUEUE: OSSendMessage(&queue, &message, OS_MESSAGE_FLAGS_NONE); break;
        case RESUME: OSResumeThread(&workers[0].thread); break;
        }
        const uint32_t returned = now();
        while (!started && now() - start < us(10000)) {} // keeps this core busy, as a title's own work would
        UNTIL(started, "idle_core");
        samples[n] = woken - start;
        calls[n] = returned - start;
        before_return += (int32_t)(returned - woken) > 0;
    }
    join(0);
    if (failed) return;
    report(name, WAKES);
    qsort(calls, WAKES, sizeof *calls, by_value);
    LOG("%s_waker call_ns=%u before_return=%d", name, to_ns(calls[WAKES / 2]), before_return);
}

// --- Priority inheritance: L (20) holds a mutex H (10) wants while M (15) is busy ------------------

static atomic_bool held, released;

static int inherit_thread(int argc, const char **argv) {
    (void)argv;
    if (argc == 0) {
        OSLockMutex(&mutex);
        held = true;
        while (!released) {}
        spin(us(5000));
        OSUnlockMutex(&mutex);
    } else if (argc == 1) {
        OSLockMutex(&mutex);
        arrive('H');
        OSUnlockMutex(&mutex);
    } else {
        spin(us(30000));
        arrive('M');
    }
    return 0;
}
static void inheritance(void) {
    static const int priorities[3] = {20, 10, 15};
    ordered = 0;
    memset(order, 0, sizeof order);
    held = released = false;
    OSInitMutex(&mutex);
    for (int n = 0; n < 3; n++) create(n, SUBJECT_CORE, priorities[n], inherit_thread);
    // L keeps the mutex until H waits for it and M is ready to run.
    resume(0);
    UNTIL(held, "lock");
    resume(1);
    UNTIL(waiting(1), "wait");
    resume(2);
    released = true;
    for (int n = 0; n < 3; n++) join(n);
    if (!failed) LOG("mutex_inheritance order=%s", order);
}

// --- Timers ----------------------------------------------------------------------------------------

static void clocks(void) {
    const OSSystemInfo *info = OSGetSystemInfo();
    const OSTime time = OSGetTime(), system = OSGetSystemTime();
    const uint32_t start = now();
    sleep_us(100000);
    const uint32_t base = now() - start;
    LOG("clocks bus_hz=%u core_hz=%u time_ppm=%d system_ppm=%d", info->busClockSpeed, info->coreClockSpeed,
        (int)((OSGetTime() - time - base) * 1000000 / base),
        (int)((OSGetSystemTime() - system - base) * 1000000 / base));
}
static void sleeps(void) {
    static const struct {
        const char *name;
        uint32_t us;
    } waits[] = {{"sleep_100us", 100}, {"sleep_1ms", 1000}, {"sleep_5ms", 5000}, {"sleep_16667us", 16667}};
    for (unsigned w = 0; w < sizeof waits / sizeof *waits; w++) {
        for (int n = 0; n < 100; n++) {
            uint32_t start = now();
            sleep_us(waits[w].us);
            samples[n] = now() - start;
        }
        report(waits[w].name, 100);
    }
}

static atomic_int ticks;
static uint32_t last_tick, first_tick, tick_core, tick_priority; // read once ticks is past ticks_wanted
static int ticks_wanted;

static void tick(void) {
    uint32_t t = now();
    const int n = ticks;
    if (n > ticks_wanted) return;
    if (n == 0) first_tick = t;
    else samples[n - 1] = t - last_tick;
    last_tick = t;
    ticks = n + 1;
}
static void report_ticks(const char *name) {
    char full[48];
    if (failed) return;
    LOG("%s_rate mean_ns=%u", name, to_ns((last_tick - first_tick) / ticks_wanted));
    strcpy(full, name);
    report(strcat(full, "_interval"), ticks_wanted);
}
static void start_ticks(int wanted) {
    ticks_wanted = wanted;
    ticks = 0;
}
static void wait_ticks(void) { UNTIL_EVERY(10000, ticks > ticks_wanted, "ticks"); }
static void alarm_tick(OSAlarm *a, OSContext *context) {
    (void)a, (void)context;
    tick();
}
static void periodic_alarm(void) {
    start_ticks(1000);
    OSCreateAlarm(&alarm);
    if (!OSSetPeriodicAlarm(&alarm, OSGetTime(), OSMillisecondsToTicks(1), alarm_tick)) fail("alarm", 0);
    wait_ticks();
    OSCancelAlarm(&alarm);
    report_ticks("alarm_1ms");
}
static void audio_tick(void) {
    if (ticks == 0) {
        tick_core = OSGetCoreId();
        tick_priority = OSGetThreadPriority(OSGetCurrentThread());
    }
    tick();
}
static void audio_frames(void) {
    AXInitParams params = {.renderer = AX_INIT_RENDERER_48KHZ, .pipeline = AX_INIT_PIPELINE_SINGLE};
    AXInitWithParams(&params);
    sleep_us(500000); // past the start of playback
    start_ticks(1000);
    const int result = AXRegisterAppFrameCallback(audio_tick);
    if (result) fail("audio_callback", result);
    wait_ticks();
    AXQuit();
    if (failed) return;
    LOG("audio_thread core_of_caller=%d priority=%u", tick_core == OSGetCoreId(), tick_priority);
    report_ticks("audio_frame");
}
static void vsync(void) {
    for (int n = 0; n < 30; n++) GX2WaitForVsync();
    start_ticks(600);
    while (ticks <= ticks_wanted) {
        GX2WaitForVsync();
        tick();
    }
    report_ticks("vsync");
}

// --- GamePad: how often a new sample arrives, and how many wait for a late reader -------------------

static void gamepad(void) {
    VPADStatus pad[16];
    VPADReadError error;
    int count = 0;
    VPADInit();
    sleep_us(100000);
    VPADRead(VPAD_CHAN_0, pad, 16, &error);
    // Without a GamePad every read fails this way. The tests after this one do not need it.
    bool absent = error == VPAD_READ_INVALID_CONTROLLER;
    uint32_t last = now();
    for (uint32_t start = now(); now() - start < us(1000000); sleep_us(500)) {
        if (VPADRead(VPAD_CHAN_0, pad, 1, &error) > 0) {
            const uint32_t t = now();
            if (count < MAX_SAMPLES) samples[count++] = t - last;
            last = t;
        }
        absent = absent && error == VPAD_READ_INVALID_CONTROLLER;
    }
    LOG("pad connected=%d", !absent);
    if (absent) return;
    if (!count) {
        fail("gamepad", error);
        return;
    }
    report("pad_interval", count);
    sleep_us(200000);
    count = VPADRead(VPAD_CHAN_0, pad, 16, &error);
    if (count <= 0) fail("gamepad_history", error);
    else LOG("pad_history samples=%d", count);
}

// --- File reads ------------------------------------------------------------------------------------

#define LARGEST 0x100000
static FSClient client;
static FSCmdBlock block;
static _Atomic uint32_t progress;
static atomic_bool stop, read_done;
static uint32_t read_finished; // these two are read once read_done is set
static int read_result;

static int counting_thread(int argc, const char **argv) {
    (void)argc, (void)argv;
    // It ends by itself too, in case the thread that sets stop has a lower priority. One writer needs no atomic
    // increment.
    for (const uint32_t start = now(), limit = TIMEOUT; !stop && now() - start < limit;) progress = progress + 1;
    return 0;
}
static void read_callback(FSClient *c, FSCmdBlock *b, FSStatus status, uint32_t param) {
    (void)c, (void)b, (void)param;
    read_finished = now();
    read_result = status;
    read_done = true;
}
static void read_part(uint8_t *data, uint32_t size, FSFileHandle file) {
    const int got = FSReadFile(&client, &block, data, 1, size, file, 0, FS_ERROR_FLAG_ALL);
    if (got != (int)size) fail("read", got);
}

// Starts four reads without waiting for any: A and C of 256 KiB, B and D of 4 KiB, in alphabetical order. orders gives
// the order of their callbacks in each round. overlapped counts the rounds in which A's callback came after D was
// started. In the others the order says nothing. The times are medians from the start of A and of B to its callback.
#define ROUNDS 8
#define LONG_READ 0x40000
#define SHORT_READ 0x1000
#define ROUND_BYTES (2 * (LONG_READ + SHORT_READ))
static FSClient second_client;
static struct {
    FSCmdBlock block;
    uint32_t started, finished; // finished and result are read once done is set
    int result;
    atomic_bool done;
} requests[4];

static void ordered_callback(FSClient *c, FSCmdBlock *b, FSStatus status, uint32_t n) {
    (void)c, (void)b;
    requests[n].finished = now();
    requests[n].result = status;
    requests[n].done = true;
}
// Reads ROUNDS * ROUND_BYTES from position on. The even requests use the first client and the odd ones the second.
static void read_order(const char *name, FSClient *const clients[2], const FSFileHandle files[2], uint8_t *data,
                       uint32_t position) {
    char orders[ROUNDS * 5]; // each order is followed by a comma, and the last one by the end of the string
    int overlapped = 0;
    uint32_t shorts[ROUNDS];
    for (int round = 0; round < ROUNDS; round++) {
        uint8_t *to = data;
        for (int n = 0; n < 4; n++) {
            const uint32_t size = n % 2 ? SHORT_READ : LONG_READ;
            FSAsyncData async = {.callback = ordered_callback, .param = n};
            FSInitCmdBlock(&requests[n].block);
            requests[n].done = false;
            requests[n].started = now();
            const int status = FSReadFileWithPosAsync(clients[n % 2], &requests[n].block, to, 1, size, position,
                                                      files[n % 2], 0, FS_ERROR_FLAG_ALL, &async);
            if (status) {
                fail("order_submit", status);
                return;
            }
            to += size;
            position += size;
        }
        char *const ends = orders + round * 5;
        for (int n = 0; n < 4; n++) {
            UNTIL(requests[n].done, "order");
            if (failed) return;
            const int wanted = n % 2 ? SHORT_READ : LONG_READ;
            if (requests[n].result != wanted) {
                fail("order_read", requests[n].result);
                return;
            }
        }
        for (int n = 0; n < 4; n++) {
            int place = 0;
            for (int other = 0; other < 4; other++) {
                const int32_t later = (int32_t)(requests[n].finished - requests[other].finished);
                place += later > 0 || (later == 0 && other < n);
            }
            ends[place] = 'A' + n;
        }
        ends[4] = round < ROUNDS - 1 ? ',' : 0;
        overlapped += (int32_t)(requests[0].finished - requests[3].started) > 0;
        samples[round] = requests[0].finished - requests[0].started;
        shorts[round] = requests[1].finished - requests[1].started;
    }
    qsort(samples, ROUNDS, sizeof *samples, by_value);
    qsort(shorts, ROUNDS, sizeof *shorts, by_value);
    LOG("%s orders=%s overlapped=%d long_ns=%u short_ns=%u", name, orders, overlapped, to_ns(samples[ROUNDS / 2]),
        to_ns(shorts[ROUNDS / 2]));
}
static void file_reads(void) {
    static const struct {
        const char *name;
        uint32_t size;
        int count;
    } reads[] = {{"read_4k", 0x1000, 64}, {"read_64k", 0x10000, 64}, {"read_1m", LARGEST, 24}};
    // wut mounts the SD card at startup.
    static const char *const paths[] = {"/vol/external01/cafe-behavior/data.bin", "/vol/content/data.bin"};
    uint8_t *data = memalign(0x40, LARGEST);
    FSFileHandle file;
    const char *path = NULL;
    FSInit();
    const int added = FSAddClient(&client, FS_ERROR_FLAG_NONE);
    if (added) {
        fail("client", added);
        return;
    }
    FSInitCmdBlock(&block);
    for (int n = 0; n < 2 && !path; n++)
        if (FSOpenFile(&client, &block, paths[n], "r", &file, FS_ERROR_FLAG_ALL) == FS_STATUS_OK) path = paths[n];
    if (!path || !data) {
        fail("file", 0);
        return;
    }
    for (int n = 0; n < 100 && !failed; n++) {
        char cwd[0x280];
        uint32_t start = now();
        const int status = FSGetCwd(&client, &block, cwd, sizeof cwd, FS_ERROR_FLAG_ALL);
        samples[n] = now() - start;
        if (status) fail("cwd", status);
    }
    if (failed) return;
    report("fs_request", 100);
    for (int n = 0; n < 50 && !failed; n++) {
        FSFileHandle again;
        uint32_t start = now();
        FSStatus status = FSOpenFile(&client, &block, path, "r", &again, FS_ERROR_FLAG_ALL);
        samples[n] = now() - start;
        const int closed = status ? 0 : FSCloseFile(&client, &block, again, FS_ERROR_FLAG_ALL);
        if (status || closed) fail("open", status ? (int)status : closed);
    }
    if (failed) return;
    report("fs_open", 50);
    // Every read takes a part of the file that no earlier read touched.
    for (unsigned r = 0; r < sizeof reads / sizeof *reads; r++) {
        for (int n = 0; n < reads[r].count && !failed; n++) {
            uint32_t start = now();
            read_part(data, reads[r].size, file);
            samples[n] = now() - start;
        }
        if (failed) return;
        report(reads[r].name, reads[r].count);
    }

    // How much of the core a lower-priority thread gets while this one waits for reads.
    stop = false;
    progress = 0;
    create(0, OSGetCoreId(), 25, counting_thread);
    resume(0);
    uint32_t count = progress, start = now();
    sleep_us(50000);
    const uint64_t alone = (uint64_t)(progress - count) * 1000000 / (now() - start);
    count = progress, start = now();
    for (int n = 0; n < 8 && !failed; n++) read_part(data, LARGEST, file);
    const uint64_t during = (uint64_t)(progress - count) * 1000000 / (now() - start);
    stop = true;
    join(0);
    if (!alone) fail("progress", 0);
    if (failed) return;
    LOG("read_leaves_core percent=%u", (uint32_t)(during * 100 / alone));

    read_done = false;
    FSAsyncData async = {.callback = read_callback};
    start = now();
    const int submitted = FSReadFileAsync(&client, &block, data, 1, LARGEST, file, 0, FS_ERROR_FLAG_ALL, &async);
    const uint32_t returned = now();
    if (submitted) fail("async", submitted);
    UNTIL(read_done, "async");
    if (!failed && read_result != LARGEST) fail("async_read", read_result);
    if (failed) return; // the process ends soon, and a late callback may still use the buffer
    LOG("read_async callback_after_return=%d return_ns=%u done_ns=%u", (int32_t)(read_finished - returned) > 0,
        to_ns(returned - start), to_ns(read_finished - start));

    FSFileHandle second_file;
    const int second = FSAddClient(&second_client, FS_ERROR_FLAG_NONE);
    if (second) {
        fail("second_client", second);
        return;
    }
    const int opened = FSOpenFile(&second_client, &block, path, "r", &second_file, FS_ERROR_FLAG_ALL);
    if (opened) {
        fail("second_open", opened);
        return;
    }
    uint32_t position = (8 + 1) * LARGEST; // the reads above
    for (unsigned r = 0; r < sizeof reads / sizeof *reads; r++) position += reads[r].size * reads[r].count;
    read_order("read_order_one_client", (FSClient *[]){&client, &client}, (FSFileHandle[]){file, file}, data, position);
    if (failed) return;
    position += ROUNDS * ROUND_BYTES;
    read_order("read_order_two_clients", (FSClient *[]){&client, &second_client}, (FSFileHandle[]){file, second_file},
               data, position);
    if (failed) return;

    const int second_closed = FSCloseFile(&second_client, &block, second_file, FS_ERROR_FLAG_ALL);
    const int second_deleted = FSDelClient(&second_client, FS_ERROR_FLAG_NONE);
    if (second_closed || second_deleted) fail("second_close", second_closed ? second_closed : second_deleted);
    const int closed = FSCloseFile(&client, &block, file, FS_ERROR_FLAG_ALL);
    const int deleted = FSDelClient(&client, FS_ERROR_FLAG_NONE);
    if (closed || deleted) fail("close", closed ? closed : deleted);
    free(data);
}

static void preemptions(void) {
    preemption("preempt_from_itself", FROM_ITSELF);
    if (!failed) preemption("preempt_from_alarm", FROM_ALARM);
    if (!failed) preemption("preempt_from_other_core", FROM_OTHER_CORE);
}
static void equal_priorities(void) {
    equal_priority("equal_default", 0);
    if (!failed) equal_priority("equal_quantum", 1000);
}
static void wake_orders(void) {
    static const char *const names[] = {"wake_event_auto", "wake_event_manual", "wake_semaphore", "wake_mutex",
                                        "wake_queue"};
    for (int kind = EVENT_AUTO; kind <= QUEUE && !failed; kind++) wake_order(names[kind], kind);
}
static void idle_core_wakes(void) {
    wake_idle_core("idle_core_resume", RESUME);
    if (!failed) wake_idle_core("idle_core_semaphore", SEMAPHORE);
    if (!failed) wake_idle_core("idle_core_message", QUEUE);
    if (!failed) wake_idle_core("idle_core_event", EVENT_AUTO);
}
static void (*const tests[])(void) = {clocks,          preemptions,  equal_priorities, wake_orders,
                                      idle_core_wakes, inheritance,  sleeps,           periodic_alarm,
                                      vsync,           audio_frames, gamepad,          file_reads};

int main(void) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    const bool graphics = WHBGfxInit();
    LOG("START version=4");
    if (!graphics) fail("graphics", 0);
    for (unsigned n = 0; n < sizeof tests / sizeof *tests && !failed; n++) tests[n]();
    LOG("DONE");
    SYSLaunchMenu();
    while (WHBProcIsRunning()) OSSleepTicks(OSMillisecondsToTicks(16));
    if (graphics) WHBGfxShutdown();
    WHBProcShutdown();
    return 0;
}
