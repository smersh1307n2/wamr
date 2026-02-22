#include <stdio.h>
#include <stdint.h>

// Native functions imported from ESP32 host
extern uint64_t get_cpu_cycles(void);
extern uint32_t get_cpu_freq_mhz(void);

__attribute__((noinline))
uint64_t fibonacci_iterative(int n) {
    if (n <= 1) {
        return n;
    }

    uint64_t a = 0, b = 1;
    for (int i = 2; i <= n; i++) {
        uint64_t temp = a + b;
        a = b;
        b = temp;
    }

    return b;
}

#define PERFORMANCE_TEST_RUNS 7000
#define FIBONACCI_N 85
#define FIBONACCI_N85_EXPECTED 259695496911122585ULL

void run_performance_test(void) {
    printf("\n\n=== Performance Benchmark: Fibonacci(%d) ===\n", FIBONACCI_N);
    printf("Running %d iterations for averaging...\n\n", PERFORMANCE_TEST_RUNS);

    volatile uint64_t result = 0;
    volatile int n = FIBONACCI_N;

    // Get CPU frequency
    uint32_t cpu_mhz = get_cpu_freq_mhz();
    printf("CPU @ %u MHz\n", cpu_mhz);

    // Measure total execution time in CPU cycles
    uint64_t start_cycles = get_cpu_cycles();
    for (int i = 0; i < PERFORMANCE_TEST_RUNS; i++) {
        result = fibonacci_iterative(n);
    }
    uint64_t end_cycles = get_cpu_cycles();

    uint64_t total_cycles = end_cycles - start_cycles;
    uint64_t avg_cycles = total_cycles / PERFORMANCE_TEST_RUNS;
    uint64_t avg_time_us = avg_cycles / cpu_mhz;

    printf("Result: %llu (Expected: %llu)\n", (unsigned long long)result, (unsigned long long)FIBONACCI_N85_EXPECTED);
    if (result == FIBONACCI_N85_EXPECTED) {
        printf("Result is CORRECT.\n");
    } else {
        printf("Result is INCORRECT!\n");
    }
    
    uint64_t total_time_us = total_cycles / cpu_mhz;
    double total_time_s = (double)total_time_us / 1000000.0;

    printf("Total CPU cycles for %d runs: %llu\n", PERFORMANCE_TEST_RUNS, (unsigned long long)total_cycles);
    printf("Total execution time: %.2f seconds\n\n", total_time_s);

    printf("Average CPU cycles per call: %llu\n", (unsigned long long)avg_cycles);
    printf("Average time per call: %llu microseconds\n", (unsigned long long)avg_time_us);
    printf("=============================================\n\n");
}

int main(void)
{
    printf("Hello from WebAssembly!\n");
    printf("Running on ESP32 with WAMR (libc-builtin)\n");
    run_performance_test();
    return 0;
}