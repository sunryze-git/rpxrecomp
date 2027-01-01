// Two threads leave an OSWaitRendezvous. The detached one on core 0 ends at once. The one on core 1 then reuses the
// other's stack, as games do. How long is that stack still in use, and does an interrupt on core 0 make it longer?
#include <coreinit/alarm.h>
#include <coreinit/debug.h>
#include <coreinit/rendezvous.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <malloc.h>
#include <string.h>
#include <sysapp/launch.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#define STACK 0x4000
typedef struct {
    OSThread t;
    uint8_t stack[STACK] __attribute__((aligned(16)));
} Thread;
static Thread *T;
static OSRendezvous meeting;
static OSAlarm alarm;
static volatile uint32_t ticks, left[2], over;
static volatile int period, overwrite, owner, lost;
static volatile uint32_t busy; // how long an interrupt takes, in ns
static uint32_t tb(void) {
    uint32_t t;
    __asm__ volatile("mftb %0" : "=r"(t));
    return t;
}
static uint32_t later; // rounds in which the ending thread left last
static uint32_t ns(uint32_t t) { return (uint32_t)OSTicksToNanoseconds((uint64_t)t); }

static void tick(OSAlarm *a, OSContext *c) {
    ticks++;
    for (uint32_t t = tb(); busy && ns(tb() - t) < busy;) {}
}
static void start(int i, OSThreadEntryPointFn fn, int arg, int prio, int attr) {
    OSCreateThread(&T[i].t, fn, arg, NULL, T[i].stack + STACK, STACK, prio, attr);
    OSResumeThread(&T[i].t);
}
static int set_alarm(int a, const char **v) {
    if (period) OSSetPeriodicAlarm(&alarm, OSMicrosecondsToTicks(100), OSMicrosecondsToTicks(period), tick);
    else OSCancelAlarm(&alarm);
    return 0;
}
static volatile uint32_t damaged;
static int ends(int a, const char **v) {
    volatile uint32_t mine[64];
    for (int i = 0; i < 64; i++) mine[i] = i;
    OSWaitRendezvous(&meeting, 3);
    left[0] = tb();
    for (int i = 0; i < 64; i++)
        if (mine[i] != (uint32_t)i) {
            damaged++;
            break;
        }
    return 0;
}
static int reuses(int a, const char **v) {
    OSWaitRendezvous(&meeting, 3);
    left[1] = tb();
    if (overwrite) memset(T[0].stack, 0xEE, STACK);
    // The state goes to "none" when a detached thread ends.
    while (*(volatile uint8_t *)&T[0].t.state != OS_THREAD_STATE_NONE) {}
    over = tb();
    return 0;
}
static int keeps(int id, const char **v) {
    for (int i = 0; i < 100; i++) {
        owner = id;
        uint32_t t = ticks;
        while (ticks == t) {}
        lost += owner != id;
        OSYieldThread();
    }
    return 0;
}

static void rounds(const char *name, int count) {
    uint32_t most = 0, slow = 0;
    uint64_t sum = 0;
    uint32_t begin = tb();
    for (int i = 0; i < count; i++) {
        OSInitRendezvous(&meeting);
        start(0, ends, 0, 18, OS_THREAD_ATTRIB_AFFINITY_CPU0 | OS_THREAD_ATTRIB_DETACHED);
        start(1, reuses, 0, 18, OS_THREAD_ATTRIB_AFFINITY_CPU1);
        OSJoinThread(&T[1].t, NULL);
        uint32_t t = over - left[1];
        later += !overwrite && (int32_t)(left[0] - left[1]) > 0;
        if (t > most) most = t;
        slow += ns(t) > 10000;
        sum += t;
    }
    WHBLogPrintf(
        "RV %s: %d rounds of %u ns, ended after the other core went on: mean %u ns, most %u ns, over 10 us %u times, left last %u, stack damaged %u",
        name, count, ns(tb() - begin) / count, ns((uint32_t)(sum / count)), ns(most), slow, later, damaged);
    later = 0;
}
static void interrupts(int us) {
    period = us;
    start(2, set_alarm, 0, 17, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    OSJoinThread(&T[2].t, NULL);
}

int main(void) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    T = memalign(64, sizeof(Thread) * 4);
    memset(T, 0, sizeof(Thread) * 4);
    OSCreateAlarm(&alarm);
    interrupts(110);
    for (int i = 1; i < 4; i++) start(i, keeps, i, 20, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    for (int i = 1; i < 4; i++) OSJoinThread(&T[i].t, NULL);
    interrupts(0);
    WHBLogPrintf("RV alarm on core 0, threads on core 1: turn lost %d of 300", lost);
    OSCreateAlarm(&alarm);
    OSSetPeriodicAlarm(&alarm, OSMicrosecondsToTicks(100), OSMicrosecondsToTicks(110), tick);
    lost = 0;
    for (int i = 1; i < 4; i++) start(i, keeps, i, 20, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    for (int i = 1; i < 4; i++) OSJoinThread(&T[i].t, NULL);
    OSCancelAlarm(&alarm);
    WHBLogPrintf("RV alarm on core 1, threads on core 1: turn lost %d of 300", lost);

    for (int pass = 0; pass < 4; pass++) {
        overwrite = pass > 0;
        interrupts(0);
        rounds(overwrite ? "no interrupts, stack overwritten" : "no interrupts", 5000);
        interrupts(50);
        rounds(overwrite ? "interrupts every 50 us, stack overwritten" : "interrupts every 50 us", 5000);
    }
    // Longer than the host's lead for a thread that goes first (kRendezvousLead).
    interrupts(0);
    busy = 700000;
    interrupts(2000);
    rounds("interrupts of 700 us every 2 ms, stack overwritten", 5000);
    interrupts(0);
    WHBLogPrint("RV done");
    SYSLaunchMenu();
    while (WHBProcIsRunning()) OSSleepTicks(OSMillisecondsToTicks(16));
    WHBLogUdpDeinit();
    WHBProcShutdown();
    return 0;
}
