#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/handlegc.h>
#include <plurality/handlegc/internal.h>
#include <plurality/kheap.h>
#include <plurality/measure.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/sched.h>
#include <plurality/smp.h>
#include <plurality/string.h>
#include <plurality/time.h>
#include <plurality/x86_64/cpu.h>

#ifndef PLURALITY_MEASURE_STEP_MS
#define PLURALITY_MEASURE_STEP_MS 2000
#endif

#define MIB ((uint64_t)1 << 20)
#define MS ((uint64_t)1000000)

/* Workload of the prototype (samples/HandleGC.Stress/Measurements.cs) */
enum
{
    LIVE_OBJECTS = 500000,      /* about 70 MiB of live data, above the L3 cache */
    MIN_PAYLOAD = 16,
    MAX_PAYLOAD = 240,
    SAMPLE_MS = 10,
    SETTLE_MS = 1000,
};

static uint64_t next_random(uint64_t *state)
{
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return *state >> 33;
}

/* Formatting: integers only */

static const char *format_ns(char *buffer, size_t capacity, uint64_t ns)
{
    if(ns < 10000)
    {
        ksnprintf(buffer, capacity, "%lu ns", ns);
    }
    else if(ns < 10 * MS)
    {
        ksnprintf(buffer, capacity, "%lu.%lu µs", ns / 1000, ns / 100 % 10);
    }
    else
    {
        ksnprintf(buffer, capacity, "%lu.%lu ms", ns / MS, ns / (MS / 10) % 10);
    }
    return buffer;
}

/* Upper bound of the histogram bucket that holds the given share (per million) of the values */
static uint64_t percentile(const uint64_t *histogram, uint64_t per_million)
{
    uint64_t total = 0;
    for(int bucket = 0; bucket < HGC_HISTOGRAM_BUCKETS; bucket++)
    {
        total += histogram[bucket];
    }
    uint64_t rank = (total * per_million + 999999) / 1000000;
    uint64_t seen = 0;
    for(int bucket = 0; bucket < HGC_HISTOGRAM_BUCKETS; bucket++)
    {
        seen += histogram[bucket];
        if(seen >= rank && seen > 0)
        {
            return bucket == 0 ? 0 : (uint64_t)1 << bucket;
        }
    }
    return 0;
}

static uint64_t mib_per_second(uint64_t bytes, uint64_t ns)
{
    return ns == 0 ? 0 : (bytes / 1024) * 1000000 / (ns / 1000 + 1) / 1024;
}

static uint64_t percent(uint64_t part, uint64_t whole)
{
    return whole == 0 ? 0 : part * 100 / whole;
}

/* The lower space is whole regions: the size rounded down */
static uint64_t lower_space(const struct hgc_config *config, uint64_t mib)
{
    return mib * MIB / config->allocation_region_size * config->allocation_region_size;
}

static uint64_t committed_bytes(void)
{
    return (pmm_managed_page_count() - pmm_free_page_count()) * PAGE_SIZE;
}

/* 1. Cost of an access through a handle: lists of 32-byte nodes, as in the benchmark of the prototype */

struct direct_node
{
    struct direct_node *next;
    uint64_t value;
    uint64_t padding[2];
};

__attribute__((noinline)) static uint64_t traverse_direct(struct direct_node *node)
{
    uint64_t sum = 0;
    while(node != NULL)
    {
        sum += node->value;
        node = node->next;
    }
    return sum;
}

__attribute__((noinline)) static uint64_t traverse_handles(uint64_t *handle)
{
    uint64_t sum = 0;
    while(handle != NULL)
    {
        struct hgc_access access = hgc_begin(handle);
        uint64_t *data = (uint64_t *)access.data;
        handle = (uint64_t *)data[0];
        sum += data[1];
        hgc_end(access);
    }
    return sum;
}

/* The best of five runs, in tenths of a nanosecond per node */
static uint64_t time_traversal(bool direct, void *head, uint32_t count, uint64_t expected)
{
    uint32_t repeats = count >= (4u << 20) ? 1 : (4u << 20) / count;
    uint64_t best = UINT64_MAX;
    for(int run = 0; run < 5; run++)
    {
        uint64_t start = time_now_ns();
        for(uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            uint64_t sum = direct ? traverse_direct(head) : traverse_handles(head);
            if(sum != expected)
            {
                panic("measure: a traversal read a wrong sum");
            }
        }
        uint64_t elapsed = time_now_ns() - start;
        best = elapsed < best ? elapsed : best;
    }
    return best * 10 / ((uint64_t)repeats * count);
}

static void measure_access(void)
{
    kprintf("\n## 1. Ціна доступу через handle\n\n");
    kprintf("Список вузлів по 32 Б, один потік, GC не працює. Найкращий із 5 прогонів, нс на вузол.\n\n");
    kprintf("| Об'єктів | Сценарій | Direct, нс | Handle, нс | Handle / Direct |\n|---:|---|---:|---:|---:|\n");
    static const uint32_t counts[] = { 16u << 10, 512u << 10 };
    for(int size = 0; size < 2; size++)
    {
        uint32_t count = counts[size];
        struct hgc_config config = hgc_config_default();
        config.lower_space_size = lower_space(&config, 64);
        config.mutator_count = 1;
        config.decommit_delay_ms = UINT32_MAX;
        if(hgc_init(&config) != HGC_OK)
        {
            panic("measure: hgc_init");
        }
        struct hgc_hardware_thread *self = hgc_get_hardware_thread(0);
        struct direct_node *nodes = kmalloc((size_t)count * sizeof(struct direct_node));
        uint64_t **handles = kmalloc((size_t)count * sizeof(uint64_t *));
        uint32_t *order = kmalloc((size_t)count * sizeof(uint32_t));
        for(uint32_t index = 0; index < count; index++)
        {
            enum hgc_status status;
            handles[index] = hgc_new(self, 16, &status);
            if(status != HGC_OK)
            {
                panic("measure: hgc_new");
            }
        }
        uint64_t random = 12345;
        for(int shuffled = 0; shuffled < 2; shuffled++)
        {
            for(uint32_t index = 0; index < count; index++)
            {
                order[index] = index;
            }
            if(shuffled)
            {
                for(uint32_t index = count - 1; index > 0; index--)
                {
                    uint32_t other = (uint32_t)(next_random(&random) % (index + 1));
                    uint32_t swap = order[index];
                    order[index] = order[other];
                    order[other] = swap;
                }
            }
            uint64_t expected = 0;
            for(uint32_t position = 0; position < count; position++)
            {
                uint32_t index = order[position];
                bool last = position + 1 == count;
                nodes[index].value = index;
                nodes[index].next = last ? NULL : &nodes[order[position + 1]];
                struct hgc_access access = hgc_begin(handles[index]);
                ((uint64_t *)access.data)[0] = last ? 0 : (uint64_t)handles[order[position + 1]];
                ((uint64_t *)access.data)[1] = index;
                hgc_end(access);
                expected += index;
            }
            uint64_t direct = time_traversal(true, &nodes[order[0]], count, expected);
            uint64_t handle = time_traversal(false, handles[order[0]], count, expected);
            kprintf("| %uK | Список, %s | %lu.%lu | %lu.%lu | %lu.%02lu× |\n", count >> 10,
                shuffled ? "перемішано" : "послідовно", direct / 10, direct % 10, handle / 10, handle % 10,
                handle / direct, handle * 100 / direct % 100);
        }
        kfree(order);
        kfree(handles);
        kfree(nodes);
        hgc_shutdown();
    }
}

/* 2-5. Mutators that allocate, read, write and delete, against the GC thread */

struct churn_mutator
{
    uint64_t **slots;
    uint32_t slot_count;
    uint64_t random;
    uint64_t allocated_bytes;       /* written by the mutator, read by the controller */
    uint64_t live_bytes;
    uint64_t accesses;
    uint64_t counted_accesses;      /* saw RSFlag */
    uint64_t latency_max_ns;
    uint64_t latency[HGC_HISTOGRAM_BUCKETS];
    bool out_of_memory;
    bool broken;
};

static struct
{
    struct churn_mutator *mutators;
    uint32_t count;
    uint32_t fraction_percent;      /* the share of new objects that replace a live one */
    uint64_t target_per_thread;     /* bytes per second; 0 = no limit */
    uint32_t generation;            /* changed with the target: the mutators restart their rate accounting */
    bool paused;
    bool record_latency;
} churn;

static void store(uint64_t *counter, uint64_t value)
{
    __atomic_store_n(counter, value, __ATOMIC_RELAXED);
}

static uint64_t load(const uint64_t *counter)
{
    return __atomic_load_n(counter, __ATOMIC_RELAXED);
}

/* Reads (and with "write" changes) an object: its first word is its handle index, the second its version */
static void churn_access(struct churn_mutator *mutator, uint64_t *handle, bool write)
{
    uint64_t start = churn.record_latency ? time_now_ns() : 0;
    struct hgc_access access = hgc_begin(handle);
    uint64_t *data = (uint64_t *)access.data;
    if(data[0] != hgc_handle_index(handle))
    {
        mutator->broken = true;
    }
    if(write)
    {
        data[1]++;
    }
    hgc_end(access);
    if(churn.record_latency)
    {
        uint64_t elapsed = time_now_ns() - start;
        mutator->latency[hgc_histogram_bucket(elapsed)]++;
        mutator->latency_max_ns = elapsed > mutator->latency_max_ns ? elapsed : mutator->latency_max_ns;
        mutator->counted_accesses += access.counted != NULL;
    }
    mutator->accesses++;
}

static void churn_body(struct hgc_hardware_thread *self, void *argument)
{
    struct churn_mutator *mutator = argument;
    uint32_t generation = UINT32_MAX;
    uint64_t start = 0;
    uint64_t base = 0;
    while(!hgc_mutator_stop_requested() && !mutator->out_of_memory && !mutator->broken)
    {
        if(__atomic_load_n(&churn.paused, __ATOMIC_ACQUIRE))
        {
            /* A sleeping mutator is not running: the GC does not wait for it */
            thread_sleep_ns(MS);
            generation = UINT32_MAX;
            continue;
        }
        uint32_t current = __atomic_load_n(&churn.generation, __ATOMIC_ACQUIRE);
        uint64_t now = time_now_ns();
        if(current != generation)
        {
            generation = current;
            start = now;
            base = mutator->allocated_bytes;
        }
        uint64_t target = __atomic_load_n(&churn.target_per_thread, __ATOMIC_RELAXED);
        if(target != 0 && mutator->allocated_bytes - base > (now - start) / 1000 * target / 1000000)
        {
            thread_sleep_ns(MS);
            continue;
        }

        uint32_t payload = MIN_PAYLOAD + (uint32_t)(next_random(&mutator->random) % (MAX_PAYLOAD - MIN_PAYLOAD));
        enum hgc_status status;
        uint64_t *handle = hgc_new(self, 16 + payload, &status);
        if(handle == NULL)
        {
            mutator->out_of_memory = true;
            break;
        }
        uint64_t length = align_up(HGC_OBJECT_HEADER_SIZE + 16 + payload, 8);
        struct hgc_access access = hgc_begin(handle);
        ((uint64_t *)access.data)[0] = hgc_handle_index(handle);
        hgc_end(access);
        churn_access(mutator, handle, false);
        store(&mutator->allocated_bytes, mutator->allocated_bytes + length);

        /* A random live object: read 60%, write 40% */
        uint32_t slot = (uint32_t)(next_random(&mutator->random) % mutator->slot_count);
        uint64_t *old = mutator->slots[slot];
        if(old != NULL)
        {
            churn_access(mutator, old, next_random(&mutator->random) % 10 >= 6);
        }
        /* Keep the new object in place of the old one, or delete it at once */
        if(next_random(&mutator->random) % 100 < churn.fraction_percent)
        {
            if(old != NULL)
            {
                struct hgc_access old_access = hgc_begin(old);
                uint64_t old_length = ((struct hgc_object_header *)(old_access.data - HGC_OBJECT_HEADER_SIZE))->length;
                hgc_end(old_access);
                store(&mutator->live_bytes, mutator->live_bytes - old_length);
                hgc_delete(self, old);
            }
            mutator->slots[slot] = handle;
            store(&mutator->live_bytes, mutator->live_bytes + length);
        }
        else
        {
            hgc_delete(self, handle);
        }
        hgc_safepoint(self);
    }
}

static uint64_t total(size_t offset)
{
    uint64_t sum = 0;
    for(uint32_t index = 0; index < churn.count; index++)
    {
        sum += load((const uint64_t *)((const uint8_t *)&churn.mutators[index] + offset));
    }
    return sum;
}

static bool churn_out_of_memory(void)
{
    bool any = false;
    for(uint32_t index = 0; index < churn.count; index++)
    {
        any |= __atomic_load_n(&churn.mutators[index].out_of_memory, __ATOMIC_RELAXED);
        if(__atomic_load_n(&churn.mutators[index].broken, __ATOMIC_RELAXED))
        {
            panic("measure: mutator %u read a wrong object", index);
        }
    }
    return any;
}

static void set_target(uint64_t target_mib)
{
    __atomic_store_n(&churn.target_per_thread, target_mib * MIB / churn.count, __ATOMIC_RELAXED);
    __atomic_add_fetch(&churn.generation, 1, __ATOMIC_RELEASE);
}

static void start_churn(uint32_t fraction_percent, uint64_t target_mib, bool gc)
{
    uint32_t cpus = cpu_count();
    churn.count = cpus > 1 ? cpus - 1 : 1;
    churn.fraction_percent = fraction_percent;
    churn.paused = false;
    churn.record_latency = false;
    struct hgc_config config = hgc_config_default();
    config.lower_space_size = lower_space(&config, 1024);
    config.mutator_count = churn.count;
    if(hgc_init(&config) != HGC_OK)
    {
        panic("measure: hgc_init");
    }
    churn.mutators = kzalloc(churn.count * sizeof(struct churn_mutator));
    set_target(target_mib);
    if(gc)
    {
        hgc_start_gc_thread();
    }
    for(uint32_t index = 0; index < churn.count; index++)
    {
        struct churn_mutator *mutator = &churn.mutators[index];
        mutator->slot_count = LIVE_OBJECTS / churn.count;
        mutator->slots = kzalloc(mutator->slot_count * sizeof(uint64_t *));
        mutator->random = 0x9E3779B97F4A7C15ull * (index + 1);
        hgc_start_mutator(index, churn_body, mutator, index % cpus);
    }
}

static void stop_churn(void)
{
    hgc_stop_gc_thread();
    hgc_stop_mutators();
    for(uint32_t index = 0; index < churn.count; index++)
    {
        kfree(churn.mutators[index].slots);
    }
    kfree(churn.mutators);
    churn.mutators = NULL;
    hgc_shutdown();
}

struct step
{
    uint64_t elapsed_ns;
    uint64_t allocated;
    uint64_t moved;
    uint64_t busy_ns;
    uint64_t phase_ns[HGC_PHASE_COUNT];
    uint64_t waits;
    uint64_t handle_waits;
    uint64_t wait_ns;
    int64_t trend_mib;              /* slope of the free space, MiB/s */
    uint64_t free_min;
    uint64_t committed_max;
    bool out_of_memory;
};

/* Sets the target, lets the mutators settle, and measures for one step */
static struct step measure_step(uint64_t target_mib, uint64_t settle_ms, uint64_t step_ms)
{
    set_target(target_mib);
    thread_sleep_ns(settle_ms * MS);
    struct hgc_statistics before = hgc_statistics;
    uint64_t allocated = total(offsetof(struct churn_mutator, allocated_bytes));
    struct step step = { .free_min = UINT64_MAX };
    /* Least squares over the samples: x in ms, y in KiB */
    int64_t count = 0, sum_x = 0, sum_y = 0, sum_xx = 0, sum_xy = 0;
    uint64_t start = time_now_ns();
    for(;;)
    {
        uint64_t now = time_now_ns();
        if(now - start >= step_ms * MS || churn_out_of_memory())
        {
            break;
        }
        uint64_t free = hgc_free_space();
        uint64_t committed = committed_bytes();
        step.free_min = free < step.free_min ? free : step.free_min;
        step.committed_max = committed > step.committed_max ? committed : step.committed_max;
        int64_t x = (int64_t)((now - start) / MS);
        int64_t y = (int64_t)(free / 1024);
        count++;
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
        thread_sleep_ns(SAMPLE_MS * MS);
    }
    step.elapsed_ns = time_now_ns() - start;
    struct hgc_statistics after = hgc_statistics;
    step.allocated = total(offsetof(struct churn_mutator, allocated_bytes)) - allocated;
    step.moved = after.moved_bytes - before.moved_bytes;
    step.busy_ns = after.busy_ns - before.busy_ns;
    for(int phase = 0; phase < HGC_PHASE_COUNT; phase++)
    {
        step.phase_ns[phase] = after.phase_ns[phase] - before.phase_ns[phase];
    }
    step.waits = after.backpressure_waits - before.backpressure_waits;
    step.handle_waits = after.handle_table_waits - before.handle_table_waits;
    step.wait_ns = after.backpressure_wait_ns - before.backpressure_wait_ns;
    int64_t variance = count * sum_xx - sum_x * sum_x;
    /* KiB/ms to MiB/s: x 1000 / 1024 */
    step.trend_mib = variance == 0 ? 0 : (count * sum_xy - sum_x * sum_y) * 1000 / 1024 / variance;
    step.out_of_memory = churn_out_of_memory();
    return step;
}

static bool print_step(const char *target_text, uint64_t target_mib, const struct step *step)
{
    uint64_t achieved = mib_per_second(step->allocated, step->elapsed_ns);
    int64_t allowed = -(int64_t)(target_mib * 2 / 100 > 8 ? target_mib * 2 / 100 : 8);
    bool kept_up = (target_mib == 0 || achieved * 100 >= target_mib * 95) && step->waits == 0 && !step->out_of_memory
        && step->trend_mib > allowed;
    kprintf("| %s | %lu | %lu | %lu %% | %lu %% / %lu %% / %lu %% / %lu %% | %lu (%lu) | %lu | %ld | %lu | %s |\n",
        target_text, achieved, mib_per_second(step->moved, step->elapsed_ns), percent(step->busy_ns, step->elapsed_ns),
        percent(step->phase_ns[HGC_PHASE_REGIONS], step->elapsed_ns),
        percent(step->phase_ns[HGC_PHASE_HANDLES], step->elapsed_ns),
        percent(step->phase_ns[HGC_PHASE_DECOMMIT], step->elapsed_ns),
        percent(step->phase_ns[HGC_PHASE_COMPACTION], step->elapsed_ns),
        step->waits, step->handle_waits, step->wait_ns / MS, step->trend_mib,
        step->free_min == UINT64_MAX ? 0 : step->free_min / MIB,
        step->out_of_memory ? "**OOM**" : kept_up ? "так" : "ні");
    return kept_up;
}

static void measure_allocation_rate(void)
{
    uint32_t cpus = cpu_count();
    kprintf("\n## 2. Темп алокацій, з яким справляється один GC-потік\n\n");
    kprintf("Мутаторів: %u, GC на окремому ядрі; %u слотів живих об'єктів по %u–%u Б корисного навантаження, нижній простір "
        "1024 МіБ, крок %u мс після %u мс встановлення. Встигає: досягнуто ≥ 95 %% цілі, без очікувань GC, тренд "
        "вільного місця вище −max(8 МіБ/с, 2 %% цілі). Час циклу й фази записуються, коли вони закінчуються, тож довгий "
        "цикл може дати понад 100 %% у кроці.\n", cpus > 1 ? cpus - 1 : 1, LIVE_OBJECTS, MIN_PAYLOAD,
        MAX_PAYLOAD, PLURALITY_MEASURE_STEP_MS, SETTLE_MS);
    static const uint32_t fractions[] = { 1, 10, 30 };
    for(int fraction = 0; fraction < 3; fraction++)
    {
        kprintf("\nЖиві: %u %%\n\n", fractions[fraction]);
        kprintf("| Ціль, MiB/s | Досягнуто | Переміщено GC, MiB/s | GC зайнятий | Час GC: регіони / handle / decommit / "
            "ущільнення | Очікувань GC (таблиця handle) | Чекали, мс | Тренд вільного, MiB/s | Вільне min, MiB | Встигає |\n");
        kprintf("|---:|---:|---:|---:|---|---:|---:|---:|---:|:---:|\n");
        uint64_t target = 128;
        start_churn(fractions[fraction], target, true);
        int failures = 0;
        bool out_of_memory = false;
        while(failures < 2 && target <= 20000)
        {
            char text[24];
            ksnprintf(text, sizeof(text), "%lu", target);
            struct step step = measure_step(target, SETTLE_MS, PLURALITY_MEASURE_STEP_MS);
            bool kept_up = print_step(text, target, &step);
            if(step.out_of_memory)
            {
                out_of_memory = true;
                break;
            }
            failures = kept_up ? 0 : failures + 1;
            target = target * 3 / 2;
        }
        if(!out_of_memory)
        {
            struct step step = measure_step(0, SETTLE_MS, PLURALITY_MEASURE_STEP_MS);
            print_step("без обмеження", 0, &step);
        }
        stop_churn();
    }
}

/* 3-5: latency of the accesses, safepoint waits and memory at one rate, with and without the GC */
static void measure_latency(void)
{
    const uint64_t rate = 128;
    uint64_t step_ms = PLURALITY_MEASURE_STEP_MS < 3000 ? PLURALITY_MEASURE_STEP_MS : 3000;
    kprintf("\n## 3. Затримка доступу\n\n");
    kprintf("Живі 10 %%, %lu MiB/s, %lu мс. Час від `hgc_begin` до `hgc_end` кожного звернення, межі "
        "гістограми — степені двійки. Без GC купа лише росте.\n\n", rate, step_ms);
    kprintf("| Режим | Звернень | p50 | p99 | p99.9 | p99.99 | max | Бачив RSFlag |\n|---|---:|---:|---:|---:|---:|---:|---:|\n");
    struct step with_gc = { 0 };
    struct hgc_statistics before = { 0 };
    struct hgc_statistics after = { 0 };
    uint64_t live = 0;
    uint64_t baseline = committed_bytes();
    uint64_t rest = 0;
    for(int gc = 0; gc < 2; gc++)
    {
        start_churn(10, rate, gc);
        thread_sleep_ns(SETTLE_MS * MS);
        churn.record_latency = true;
        before = hgc_statistics;
        struct step step = measure_step(rate, 0, step_ms);
        churn.record_latency = false;
        after = hgc_statistics;
        uint64_t histogram[HGC_HISTOGRAM_BUCKETS] = { 0 };
        uint64_t accesses = 0, counted = 0, max = 0;
        for(uint32_t index = 0; index < churn.count; index++)
        {
            struct churn_mutator *mutator = &churn.mutators[index];
            for(int bucket = 0; bucket < HGC_HISTOGRAM_BUCKETS; bucket++)
            {
                histogram[bucket] += mutator->latency[bucket];
                accesses += mutator->latency[bucket];
            }
            counted += mutator->counted_accesses;
            max = mutator->latency_max_ns > max ? mutator->latency_max_ns : max;
        }
        char b[6][24];
        kprintf("| %s | %lu | %s | %s | %s | %s | %s | %lu.%03lu %% |%s\n", gc ? "GC працює" : "без GC", accesses,
            format_ns(b[0], 24, percentile(histogram, 500000)), format_ns(b[1], 24, percentile(histogram, 990000)),
            format_ns(b[2], 24, percentile(histogram, 999000)), format_ns(b[3], 24, percentile(histogram, 999900)),
            format_ns(b[4], 24, max), accesses == 0 ? 0 : counted * 100 / accesses,
            accesses == 0 ? 0 : counted * 100000 / accesses % 1000, step.out_of_memory ? " **OOM**" : "");
        if(gc)
        {
            with_gc = step;
            /* Memory at rest: the mutators stop allocating and keep their objects; the GC decommits after its delay */
            live = total(offsetof(struct churn_mutator, live_bytes));
            __atomic_store_n(&churn.paused, true, __ATOMIC_RELEASE);
            thread_sleep_ns((hgc.config.decommit_delay_ms + 1500) * MS);
            rest = committed_bytes();
        }
        stop_churn();
    }

    kprintf("\n## 4. Очікування safepoint'ів GC-потоком\n\n");
    uint64_t waits = after.safepoint_waits - before.safepoint_waits;
    uint64_t histogram[HGC_HISTOGRAM_BUCKETS];
    for(int bucket = 0; bucket < HGC_HISTOGRAM_BUCKETS; bucket++)
    {
        histogram[bucket] = after.safepoint_histogram[bucket] - before.safepoint_histogram[bucket];
    }
    char b[4][24];
    kprintf("| Мутаторів | MarkBatchBytes | Очікувань/с | Середнє | p50 | p99 | max (за весь прогін) | Частка часу GC | GC зайнятий |\n");
    kprintf("|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n");
    uint64_t wait_ns = after.safepoint_wait_ns - before.safepoint_wait_ns;
    kprintf("| %u | %u KiB | %lu | %s | %s | %s | %s | %lu %% | %lu %% |\n", churn.count, hgc_config_default().mark_batch_bytes / 1024,
        waits * 1000 / (with_gc.elapsed_ns / MS + 1), format_ns(b[0], 24, waits == 0 ? 0 : wait_ns / waits),
        format_ns(b[1], 24, percentile(histogram, 500000)), format_ns(b[2], 24, percentile(histogram, 990000)),
        format_ns(b[3], 24, after.safepoint_wait_max_ns), percent(wait_ns, with_gc.busy_ns),
        percent(with_gc.busy_ns, with_gc.elapsed_ns));

    kprintf("\n## 5. Пам'ять\n\n");
    kprintf("Закомічена фізична пам'ять понад ту, що була до старту (ядро, таблиці сторінок, купи HandleGC).\n\n");
    kprintf("| Живих даних, MiB | Під навантаженням max, MiB | У спокої через %u мс, MiB |\n|---:|---:|---:|\n",
        hgc_config_default().decommit_delay_ms + 1500);
    kprintf("| %lu | %lu | %lu |\n", live / MIB,
        with_gc.committed_max > baseline ? (with_gc.committed_max - baseline) / MIB : 0,
        rest > baseline ? (rest - baseline) / MIB : 0);
}

static void print_machine(void)
{
    struct cpuid_result vendor = cpuid(0, 0);
    char name[13];
    memcpy(name, &vendor.ebx, 4);
    memcpy(name + 4, &vendor.edx, 4);
    memcpy(name + 8, &vendor.ecx, 4);
    name[12] = 0;
    char hypervisor[13] = "немає";
    if((cpuid(1, 0).ecx & (1u << 31)) != 0)
    {
        struct cpuid_result leaf = cpuid(0x40000000, 0);
        memcpy(hypervisor, &leaf.ebx, 4);
        memcpy(hypervisor + 4, &leaf.ecx, 4);
        memcpy(hypervisor + 8, &leaf.edx, 4);
        hypervisor[12] = 0;
    }
    char brand[49] = { 0 };
    for(uint32_t leaf = 0; leaf < 3; leaf++)
    {
        struct cpuid_result part = cpuid(0x80000002 + leaf, 0);
        memcpy(brand + leaf * 16, &part, 16);
    }
    kprintf("# Plurality: вимірювання HandleGC\n\n");
    kprintf("| | |\n|---|---|\n");
    kprintf("| Процесор | %s (%s) |\n| Гіпервізор | %s |\n| Ядер | %u |\n| TSC | %lu МГц, %s |\n| Пам'ять | %lu МіБ |\n",
        brand, name, hypervisor, cpu_count(), time_tsc_hz() / 1000000,
        time_tsc_invariant() ? "invariant" : "не invariant", pmm_managed_page_count() * PAGE_SIZE / MIB);
}

void measure_all(void)
{
    kprintf("=== measure begin\n");
    print_machine();
    measure_access();
    measure_allocation_rate();
    measure_latency();
    kprintf("=== measure end\n");
    kprintf("Plurality: measure complete\n");
}
