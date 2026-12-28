#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t wake_ms;
    int64_t result;
    int id;
    int done;
} DetTask;

typedef struct {
    int64_t now_ms;
    uint64_t rng_state;
    DetTask tasks[4];
    int task_count;
} DetRuntime;

static void det_init(DetRuntime *rt, uint64_t seed) {
    rt->now_ms = 0;
    rt->rng_state = seed;
    rt->task_count = 0;
}

static int64_t det_race(DetRuntime *rt, int64_t sleep_a, int64_t val_a,
                        int64_t sleep_b, int64_t val_b) {
    rt->task_count = 2;
    rt->tasks[0] = (DetTask){ .wake_ms = rt->now_ms + sleep_a, .result = val_a, .id = 0, .done = 0 };
    rt->tasks[1] = (DetTask){ .wake_ms = rt->now_ms + sleep_b, .result = val_b, .id = 1, .done = 0 };

    int winner = (rt->tasks[0].wake_ms <= rt->tasks[1].wake_ms) ? 0 : 1;
    rt->now_ms = rt->tasks[winner].wake_ms;
    rt->tasks[winner].done = 1;
    int64_t res = rt->tasks[winner].result;
    rt->task_count = 0;
    return res;
}

int main(void) {
    DetRuntime rt;
    det_init(&rt, 0);
    int64_t wins = 0;
    for (int64_t i = 0; i < 1000; i++) {
        wins += det_race(&rt, 40, 1, 10, 2);
    }
    if (wins != 2000 || rt.now_ms != 10000) return 1;
    printf("%lld\n", (long long)wins);
    return 0;
}
