#include "screen.h"

static volatile int value;
struct Initializer {
    Initializer() { value = 42; }
};
static Initializer init;

static volatile bool cleaned;
struct Cleanup {
    ~Cleanup() { cleaned = true; }
};

__attribute__((noinline)) static void throw_value() {
    throw int(value);
}

__attribute__((noinline)) static void raise_value() {
    Cleanup cleanup;
    throw_value();
}

int main() {
    bool passed = false;
    try {
        raise_value();
    } catch (int n) {
        passed = n == 42 && cleaned;
    }
    show_result("C++ constructor and exception", passed);
}
