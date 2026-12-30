#include "screen.h"
#include <stdbool.h>

static OSThread thread;
static unsigned char stack[32768] __attribute__((aligned(16)));

static __attribute__((noinline)) int dispatch(unsigned i, int x) {
    switch (i) {
    case 0: return x + 7;
    case 1: return x * 3;
    case 2: return x ^ 15;
    case 3: return x - 3;
    case 4: return x << 2;
    case 5: return x | 32;
    case 6: return x / 2;
    case 7: return x * x;
    case 8: return x & 7;
    case 9: return -x;
    default: return 99;
    }
}

static int worker(int argc, const char **argv) {
    const int expected[] = {17, 30, 5, 7, 40, 42, 5, 100, 2, -10, 99};
    for (unsigned i = 0; i < sizeof(expected) / sizeof(*expected); ++i)
        if (dispatch(i, argc) != expected[i]) return 1;

    float pair[] = {argc * 1.25f, argc * -0.75f};
    __asm__ volatile("psq_l 0,0(%0),0,0\n"
                     "ps_add 0,0,0\n"
                     "psq_st 0,0(%0),0,0"
                     :
                     : "b"(pair)
                     : "fr0", "memory");
    return pair[0] == 25 && pair[1] == -15 ? 0 : 2;
}

int main(void) {
    int result = -1;
    if (OSCreateThread(&thread, worker, 10, NULL, stack + sizeof(stack), sizeof(stack), 16,
                       OS_THREAD_ATTRIB_AFFINITY_ANY)) {
        OSResumeThread(&thread);
        OSJoinThread(&thread, &result);
    }
    show_result("Switch, paired singles and OSThread " OPTIMIZATION, result == 0);
}
