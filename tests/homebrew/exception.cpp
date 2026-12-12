#include "screen.h"

static volatile int value;
struct Initializer {
    Initializer() { value = 42; }
};
static Initializer init;

static volatile unsigned cleaned;
struct Cleanup {
    ~Cleanup() { cleaned = cleaned + 1; }
};

__attribute__((noinline)) static void throw_value() {
    throw int(value);
}

__attribute__((noinline)) static void raise_value(unsigned depth) {
    Cleanup cleanup;
    if (depth) raise_value(depth - 1);
    else throw_value();
}

int main() {
    bool passed = false;
    try {
        raise_value(80);
    } catch (int n) {
        passed = n == 42 && cleaned == 81;
    }
    show_result("C++ constructor and exception", passed);
}
