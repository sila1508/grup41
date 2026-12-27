
#define _POSIX_C_SOURCE 200809L

#include "common/config_parser.h"
#include "common/deadlock_detector.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

/*
 * Sakarya Universitesi - Isletim Sistemleri Projesi
 * Kisi 3 - Ana program
 *
 * Yapilandirma dosyasini okur, tamponlari ve is parcaciklarini olusturur.
 * Belirlenen sure sonunda sistemi durdurur ve performans ozetini yazdirir.
 */

void *producer_thread(void *arg);
void *consumer_thread(void *arg);

static DeadlockDetector dd;
static BoundedBuffer *bufs[MAX_BUFFERS];

static ProducerArgs producer_args[CONFIG_MAX_THREADS];
static ConsumerArgs consumer_args[CONFIG_MAX_THREADS];
static pthread_t thread_ids[CONFIG_MAX_THREADS];

static volatile bool running = true;

static struct timespec start_time;
static double first_deadlock_ms = -1.0;

static void on_deadlock_detected(const DeadlockReport *rep, void *ctx) {
    (void)rep;
    (void)ctx;

    if (first_deadlock_ms < 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        first_deadlock_ms = timespec_diff_ms(&start_time, &now);
    }
}

static double get_cpu_time(void) {
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);

    return (double)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
           (double)(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

static int start_thread(const SimConfig *cfg, int i, int *chain_no) {
    const ThreadConfig *t = &cfg->threads[i];

    if (t->role == THREAD_ROLE_PRODUCER) {
        ProducerArgs *p = &producer_args[i];

        snprintf(p->name, sizeof(p->name), "%s", t->name);
        p->target_buffer = bufs[config_find_buffer(cfg, t->target_buffer)];
        p->interval_ms = t->interval_ms;
        p->running = &running;

        return pthread_create(&thread_ids[i], NULL, producer_thread, p);
    }

    ConsumerArgs *c = &consumer_args[i];

    snprintf(c->name, sizeof(c->name), "%s", t->name);
    c->source_buffer = bufs[config_find_buffer(cfg, t->source_buffer)];
    c->interval_ms = t->interval_ms;
    c->running = &running;

    if (t->role == THREAD_ROLE_CHAINED) {
        c->target_buffer = bufs[config_find_buffer(cfg, t->target_buffer)];

        if (cfg->deadlock_mode && c->target_buffer != c->source_buffer) {
            c->hold_both_locks = true;
            c->reverse_lock_order = ((*chain_no)++ % 2) == 1;
        }
    }

    return pthread_create(&thread_ids[i], NULL, consumer_thread, c);
}

static void print_summary(const SimConfig *cfg, double elapsed_s, double cpu_s) {
    unsigned long long produced = 0;
    unsigned long long consumed = 0;
    unsigned long long waits = 0;
    unsigned long long locks = 0;

    double wait_ms = 0;
    double blocked_ms = 0;

    for (int i = 0; i < cfg->thread_count; i++) {
        bool is_producer = cfg->threads[i].role == THREAD_ROLE_PRODUCER;

        const ThreadMetrics *m = is_producer
            ? &producer_args[i].metrics
            : &consumer_args[i].metrics;

        if (is_producer) {
            produced += m->items_produced;
        }

        consumed += m->items_consumed;
        waits += m->wait_count;
        wait_ms += m->total_wait_ms;
        locks += m->block_count;
        blocked_ms += m->total_blocked_ms;
    }

    DeadlockMetrics metrics;
    dd_get_metrics(&dd, &metrics);

    printf("\n========== PERFORMANS OZETI ==========\n");
    printf("Calisma suresi              : %.2f sn\n", elapsed_s);
    printf("Ureticilerin urettigi oge   : %llu\n", produced);
    printf("Tuketilen oge (tum asamalar): %llu\n", consumed);
    printf("Verim (tuketim/sn)          : %.2f\n",
           (double)consumed / elapsed_s);

    printf("Ort. tampon bekleme         : %.3f ms (%llu bekleme)\n",
           waits ? wait_ms / (double)waits : 0.0, waits);

    printf("Ort. kilit bloke suresi     : %.4f ms (%llu kilit)\n",
           locks ? blocked_ms / (double)locks : 0.0, locks);

    printf("Toplam kilit bloke suresi   : %.2f ms\n", blocked_ms);

    printf("Esigi asan bloke olayi      : %llu (toplam %llu ms)\n",
           (unsigned long long)metrics.total_blocked_events,
           (unsigned long long)metrics.total_blocked_ms);

    printf("En uzun kilit beklemesi     : %llu ms\n",
           (unsigned long long)metrics.max_wait_ms);

    printf("Kilitlenme                  : %s\n",
           first_deadlock_ms >= 0
               ? "VAR (kalici, 1 adet)"
               : "tespit edilmedi");

    if (first_deadlock_ms >= 0) {
        printf("Ilk tespit ani              : %.0f ms\n",
               first_deadlock_ms);
    }

    printf("CPU kullanimi               : %%%.2f (tek cekirdege gore)\n",
           100.0 * cpu_s / elapsed_s);

    printf("======================================\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Kullanim: %s <dosya.cfg> [sure_sn]\n", argv[0]);
        return 1;
    }

    static SimConfig cfg;
    char err[256];

    if (config_parse_file(argv[1], &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "Yapilandirma hatasi (%s): %s\n", argv[1], err);
        return 1;
    }

    int duration = (argc > 2) ? atoi(argv[2]) : cfg.duration_sec;

    if (duration <= 0) {
        fprintf(stderr, "Sure pozitif olmali.\n");
        return 1;
    }

    config_print_summary(&cfg);

    for (int i = 0; i < cfg.buffer_count; i++) {
        bufs[i] = buffer_create(cfg.buffers[i].name,
                                cfg.buffers[i].capacity);

        if (!bufs[i]) {
            fprintf(stderr, "Tampon olusturulamadi.\n");
            return 1;
        }
    }

    if (dd_init(&dd, cfg.blocked_threshold_ms) != 0) {
        fprintf(stderr, "Kilitlenme dedektoru baslatilamadi.\n");
        return 1;
    }

    dd_attach_to_utils(&dd);

    clock_gettime(CLOCK_MONOTONIC, &start_time);

    if (dd_start_monitor(&dd, cfg.check_interval_ms,
                         on_deadlock_detected, NULL) != 0) {
        fprintf(stderr, "Izleyici baslatilamadi.\n");
        return 1;
    }

    double cpu_start = get_cpu_time();
    int chain_no = 0;

    /* Once ureticiler, sonra tuketiciler baslatilir */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < cfg.thread_count; i++) {
            bool is_producer =
                cfg.threads[i].role == THREAD_ROLE_PRODUCER;

            if (is_producer != (pass == 0)) {
                continue;
            }

            if (start_thread(&cfg, i, &chain_no) != 0) {
                fprintf(stderr, "Is parcacigi olusturulamadi.\n");
                return 1;
            }
        }

        if (pass == 0 && cfg.deadlock_mode) {
            sleep_ms(200);
        }
    }

    sleep((unsigned)duration);

    struct timespec end_time;
    clock_gettime(CLOCK_MONOTONIC, &end_time);

    double elapsed_s =
        timespec_diff_ms(&start_time, &end_time) / 1000.0;

    double cpu_s = get_cpu_time() - cpu_start;

    dd_stop_monitor(&dd);
    running = false;

    if (first_deadlock_ms >= 0) {
        print_summary(&cfg, elapsed_s, cpu_s);
        fflush(stdout);
        _exit(0);
    }

    for (int i = 0; i < cfg.buffer_count; i++) {
        buffer_signal_shutdown(bufs[i]);
    }

    for (int i = 0; i < cfg.thread_count; i++) {
        pthread_join(thread_ids[i], NULL);
    }

    print_summary(&cfg, elapsed_s, cpu_s);

    dd_detach_from_utils();
    dd_destroy(&dd);

    for (int i = 0; i < cfg.buffer_count; i++) {
        buffer_destroy(bufs[i]);
    }

    return 0;
}
