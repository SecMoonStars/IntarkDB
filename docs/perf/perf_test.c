/*
 * IntarkDB KV Performance Test Suite
 * Tests single PUT/GET, batch write, handle pool, and mixed workloads.
 * Used to compare performance across optimization phases.
 */
#include <intarkdb_kv.h>
#include <intarkdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <pthread.h>
#include <math.h>

#define TEST_DIR "/tmp/perf_test"
#define VAL_SIZE 256
#define KEY_PREFIX "perf_key_"

/* ================================================================
 * Helpers
 * ================================================================ */

static double now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

static void gen_key(char *buf, int n, int i) {
    snprintf(buf, n, KEY_PREFIX "%08d", i);
}

static void gen_val(char *buf, int n, int i) {
    snprintf(buf, n, "value_%08d_padding_padding_padding_padding_padding_padding_"
             "padding_padding_padding_padding_padding_padding_padding_padding_"
             "padding_padding_padding_padding_padding_padding_padding_padding_"
             "padding_padding_padding_padding_end", i);
}

/* helper to set up db + connection, returns 0 on success */
static int setup(intarkdb_database_kv *db, intarkdb_connection_kv *conn) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf " TEST_DIR "/intarkdb");
    system(cmd);

    if (intarkdb_open_kv(TEST_DIR, db) != 0) return -1;
    if (intarkdb_connect_kv(*db, conn) != 0) {
        intarkdb_close_kv(db);
        return -1;
    }
    return 0;
}

static void teardown(intarkdb_database_kv *db, intarkdb_connection_kv *conn) {
    intarkdb_disconnect_kv(conn);
    intarkdb_close_kv(db);
}

/* ================================================================
 * Test 1: Single PUT throughput
 * ================================================================ */
typedef struct {
    double ops_per_sec;
    double avg_latency_ms;
    int errors;
} put_result_t;

static put_result_t test_single_put(intarkdb_database_kv db, int count) {
    put_result_t r = {0};
    intarkdb_connection_kv conn;

    if (intarkdb_connect_kv(db, &conn) != 0) {
        r.errors = -1;
        return r;
    }

    double *latencies = (double*)malloc(sizeof(double) * count);
    char kbuf[64], vbuf[VAL_SIZE];
    double start = now_ms();

    for (int i = 0; i < count; i++) {
        gen_key(kbuf, sizeof(kbuf), i);
        gen_val(vbuf, sizeof(vbuf), i);

        double t0 = now_ms();
        KvReply *rep = (KvReply*)intarkdb_set(conn, kbuf, vbuf);
        double t1 = now_ms();

        if (rep->type != 0) {
            r.errors++;
        }
        latencies[i] = t1 - t0;
    }

    double elapsed = now_ms() - start;
    r.ops_per_sec = count * 1000.0 / elapsed;

    /* avg latency */
    double sum = 0;
    for (int i = 0; i < count; i++) sum += latencies[i];
    r.avg_latency_ms = sum / count;

    free(latencies);
    intarkdb_disconnect_kv(&conn);
    return r;
}

/* ================================================================
 * Test 2: Single GET throughput
 * ================================================================ */
typedef struct {
    double ops_per_sec;
    double avg_latency_ms;
    int errors;
    int misses;
} get_result_t;

static get_result_t test_single_get(intarkdb_database_kv db, int count) {
    get_result_t r = {0};
    intarkdb_connection_kv conn;

    if (intarkdb_connect_kv(db, &conn) != 0) {
        r.errors = -1;
        return r;
    }

    /* first, PUT all keys */
    char kbuf[64], vbuf[VAL_SIZE];
    for (int i = 0; i < count; i++) {
        gen_key(kbuf, sizeof(kbuf), i);
        gen_val(vbuf, sizeof(vbuf), i);
        intarkdb_set(conn, kbuf, vbuf);
    }

    /* then GET them */
    double *latencies = (double*)malloc(sizeof(double) * count);
    double start = now_ms();

    for (int i = 0; i < count; i++) {
        gen_key(kbuf, sizeof(kbuf), i);

        double t0 = now_ms();
        KvReply *rep = (KvReply*)intarkdb_get(conn, kbuf);
        double t1 = now_ms();

        if (rep->type != 0) {
            r.errors++;
        } else if (rep->len == 0) {
            r.misses++;
        }
        latencies[i] = t1 - t0;
    }

    double elapsed = now_ms() - start;
    r.ops_per_sec = count * 1000.0 / elapsed;

    double sum = 0;
    for (int i = 0; i < count; i++) sum += latencies[i];
    r.avg_latency_ms = sum / count;

    free(latencies);
    intarkdb_disconnect_kv(&conn);
    return r;
}

/* ================================================================
 * Test 3: Batch PUT throughput (only when HAS_BATCH_SET is defined)
 * ================================================================ */
#ifdef HAS_BATCH_SET
typedef struct {
    double ops_per_sec;
    double elapsed_ms;
    int errors;
    int batch_size;
} batch_result_t;

static batch_result_t test_batch_put(intarkdb_connection_kv conn, int total, int batch_size) {
    batch_result_t r = {0};
    r.batch_size = batch_size;

    char kbuf[batch_size][64], vbuf[batch_size][VAL_SIZE];
    const char *keys[batch_size], *vals[batch_size];

    for (int i = 0; i < batch_size; i++) {
        keys[i] = kbuf[i];
        vals[i] = vbuf[i];
    }

    int base = 0;
    double start = now_ms();

    while (base < total) {
        int n = (base + batch_size <= total) ? batch_size : (total - base);
        for (int i = 0; i < n; i++) {
            gen_key(kbuf[i], sizeof(kbuf[i]), base + i);
            gen_val(vbuf[i], sizeof(vbuf[i]), base + i);
        }
        int ret = intarkdb_batch_set(conn, keys, vals, n);
        if (ret != 0) r.errors++;
        base += n;
    }

    r.elapsed_ms = now_ms() - start;
    r.ops_per_sec = total * 1000.0 / r.elapsed_ms;
    return r;
}
#endif

/* ================================================================
 * Test 4: Handle pool stress (connect/disconnect throughput)
 *   Measures conn/sec for repeated alloc/free. Phase 2 TLS
 *   optimization should show significant improvement here.
 * ================================================================ */
typedef struct {
    double conns_per_sec;
    int errors;
    int total_conns;
} handle_pool_result_t;

static handle_pool_result_t test_handle_pool(intarkdb_database_kv db, int total_conns) {
    handle_pool_result_t r = {0, 0, total_conns};

    double start = now_ms();
    for (int i = 0; i < total_conns; i++) {
        intarkdb_connection_kv conn;
        if (intarkdb_connect_kv(db, &conn) != 0) {
            r.errors++;
        } else {
            intarkdb_disconnect_kv(&conn);
        }
    }
    double elapsed = now_ms() - start;
    r.conns_per_sec = total_conns * 1000.0 / elapsed;
    return r;
}

/* Multi-threaded variant for handle pool */
typedef struct {
    intarkdb_database_kv db;
    int conns_per_thread;
    int errors;
    double elapsed_ms;
} mt_handle_pool_args_t;

static void* mt_handle_pool_thread(void *arg) {
    mt_handle_pool_args_t *a = (mt_handle_pool_args_t*)arg;
    double start = now_ms();

    for (int i = 0; i < a->conns_per_thread; i++) {
        intarkdb_connection_kv conn;
        if (intarkdb_connect_kv(a->db, &conn) != 0) {
            a->errors++;
        } else {
            intarkdb_disconnect_kv(&conn);
        }
    }

    a->elapsed_ms = now_ms() - start;
    return NULL;
}

static handle_pool_result_t test_handle_pool_mt(intarkdb_database_kv db, int total_conns, int nthreads) {
    handle_pool_result_t r = {0, 0, total_conns};
    pthread_t threads[nthreads];
    mt_handle_pool_args_t args[nthreads];
    int conns_per_thread = total_conns / nthreads;

    double start = now_ms();
    for (int i = 0; i < nthreads; i++) {
        args[i].db = db;
        args[i].conns_per_thread = conns_per_thread;
        args[i].errors = 0;
        pthread_create(&threads[i], NULL, mt_handle_pool_thread, &args[i]);
    }
    for (int i = 0; i < nthreads; i++) {
        pthread_join(threads[i], NULL);
        r.errors += args[i].errors;
    }
    double elapsed = now_ms() - start;
    r.conns_per_sec = total_conns * 1000.0 / elapsed;
    return r;
}

/* ================================================================
 * Test 5: Mixed workload (30% PUT, 50% GET, 20% DEL)
 * ================================================================ */
typedef struct {
    double ops_per_sec;
    int errors;
} mixed_result_t;

static mixed_result_t test_mixed_workload(intarkdb_database_kv db, int total_ops) {
    mixed_result_t r = {0};
    intarkdb_connection_kv conn;

    if (intarkdb_connect_kv(db, &conn) != 0) {
        r.errors = -1;
        return r;
    }

    /* pre-populate some keys for GET/DEL */
    char kbuf[64], vbuf[VAL_SIZE];
    for (int i = 0; i < 1000; i++) {
        gen_key(kbuf, sizeof(kbuf), i);
        gen_val(vbuf, sizeof(vbuf), i);
        intarkdb_set(conn, kbuf, vbuf);
    }

    double start = now_ms();
    for (int i = 0; i < total_ops; i++) {
        int op = rand() % 10;
        int idx = rand() % 2000;
        gen_key(kbuf, sizeof(kbuf), idx);

        if (op < 3) { /* 30% PUT */
            gen_val(vbuf, sizeof(vbuf), idx);
            KvReply *rep = (KvReply*)intarkdb_set(conn, kbuf, vbuf);
            if (rep->type != 0) r.errors++;
        } else if (op < 8) { /* 50% GET */
            KvReply *rep = (KvReply*)intarkdb_get(conn, kbuf);
            if (rep->type != 0) r.errors++;
        } else { /* 20% DEL */
            KvReply *rep = (KvReply*)intarkdb_del(conn, kbuf);
            if (rep->type != 0) r.errors++;
        }
    }
    double elapsed = now_ms() - start;
    r.ops_per_sec = total_ops * 1000.0 / elapsed;

    intarkdb_disconnect_kv(&conn);
    return r;
}

/* ================================================================
 * MAIN
 * ================================================================ */
int main(void) {
    printf("============================================================\n");
    printf("  IntarkDB KV Performance Test Suite\n");
    printf("============================================================\n\n");

    fflush(stdout);

    intarkdb_database_kv db;
    intarkdb_connection_kv conn;

    /* --- Setup --- */
    printf("[SETUP] Opening database at " TEST_DIR "...\n");
    fflush(stdout);
    if (setup(&db, &conn) != 0) {
        printf("FATAL: setup failed\n");
        return 1;
    }
    printf("[SETUP] OK\n\n");

    /* === Test 1: Single PUT === */
    {
        int N = 500;
        printf("--- Test 1: Single PUT (%d keys, sequential) ---\n", N);
        fflush(stdout);
        put_result_t r = test_single_put(db, N);
        if (r.errors < 0) {
            printf("  FAIL (connect error)\n");
        } else {
            printf("  ops/sec       : %.0f\n", r.ops_per_sec);
            printf("  avg latency   : %.3f ms\n", r.avg_latency_ms);
            printf("  errors        : %d\n", r.errors);
        }
        printf("\n");
        fflush(stdout);
    }

    /* === Test 2: Single GET === */
    {
        int N = 500;
        printf("--- Test 2: Single GET (%d keys, sequential) ---\n", N);
        fflush(stdout);
        get_result_t r = test_single_get(db, N);
        if (r.errors < 0) {
            printf("  FAIL (connect error)\n");
        } else {
            printf("  ops/sec       : %.0f\n", r.ops_per_sec);
            printf("  avg latency   : %.3f ms\n", r.avg_latency_ms);
            printf("  errors        : %d\n", r.errors);
            printf("  misses        : %d\n", r.misses);
        }
        printf("\n");
        fflush(stdout);
    }

#ifdef HAS_BATCH_SET
    /* === Test 3: Batch PUT === */
    {
        int total = 1000;
        int batch_sizes[] = {10, 50, 100, 500};
        int n_sizes = sizeof(batch_sizes) / sizeof(batch_sizes[0]);
        printf("--- Test 3: Batch PUT (%d total pairs) ---\n", total);
        fflush(stdout);
        for (int i = 0; i < n_sizes; i++) {
            intarkdb_connection_kv c2;
            intarkdb_connect_kv(db, &c2);

            batch_result_t r = test_batch_put(c2, total, batch_sizes[i]);
            printf("  batch_size=%4d : %.0f ops/sec, %.0f ms, %d errors\n",
                   r.batch_size, r.ops_per_sec, r.elapsed_ms, r.errors);

            intarkdb_disconnect_kv(&c2);
        }
        fflush(stdout);
        printf("\n");
    }
#endif

    /* === Test 4: Handle Pool Stress (single-threaded) === */
    {
        int N = 500;
        printf("--- Test 4: Handle Pool Stress (single-thread, %d conns) ---\n", N);
        fflush(stdout);
        handle_pool_result_t r = test_handle_pool(db, N);
        printf("  conns/sec     : %.0f\n", r.conns_per_sec);
        printf("  errors        : %d\n", r.errors);
        printf("\n");
        fflush(stdout);
    }

    /* === Test 4b: Handle Pool Stress (multi-threaded) === */
    {
        int N = 400;
        int T = 4;
        printf("--- Test 4b: Handle Pool Stress (multi-thread, %d threads × %d conns) ---\n", T, N / T);
        fflush(stdout);
        handle_pool_result_t r = test_handle_pool_mt(db, N, T);
        printf("  total conns   : %d\n", N);
        printf("  conns/sec     : %.0f\n", r.conns_per_sec);
        printf("  errors        : %d\n", r.errors);
        printf("\n");
        fflush(stdout);
    }

    /* === Test 5: Mixed Workload === */
    {
        int N = 1000;
        printf("--- Test 5: Mixed Workload (%d ops, 30%% PUT / 50%% GET / 20%% DEL) ---\n", N);
        fflush(stdout);
        mixed_result_t r = test_mixed_workload(db, N);
        if (r.errors < 0) {
            printf("  FAIL (connect error)\n");
        } else {
            printf("  ops/sec       : %.0f\n", r.ops_per_sec);
            printf("  errors        : %d\n", r.errors);
        }
        printf("\n");
        fflush(stdout);
    }

    /* === Test 6: Sequential Write Throughput === */
    {
        int N = 1000;
        printf("--- Test 6: Sequential Write Throughput (%d puts) ---\n", N);
        fflush(stdout);

        intarkdb_connection_kv c1;
        intarkdb_connect_kv(db, &c1);
        double start_indiv = now_ms();
        char kbuf[64], vbuf[VAL_SIZE];
        for (int i = 0; i < N; i++) {
            gen_key(kbuf, sizeof(kbuf), 10000 + i);
            gen_val(vbuf, sizeof(vbuf), 10000 + i);
            intarkdb_set(c1, kbuf, vbuf);
        }
        double indiv_ms = now_ms() - start_indiv;
        double indiv_rate = N * 1000.0 / indiv_ms;
        intarkdb_disconnect_kv(&c1);
        printf("  Individual    : %.0f ops/sec (%.0f ms)\n", indiv_rate, indiv_ms);

#ifdef HAS_BATCH_SET
        intarkdb_connection_kv c2;
        intarkdb_connect_kv(db, &c2);
        char kbuf2[N][64], vbuf2[N][VAL_SIZE];
        const char *keys[N], *vals[N];
        for (int i = 0; i < N; i++) {
            gen_key(kbuf2[i], sizeof(kbuf2[i]), 20000 + i);
            gen_val(vbuf2[i], sizeof(vbuf2[i]), 20000 + i);
            keys[i] = kbuf2[i];
            vals[i] = vbuf2[i];
        }
        double start_batch = now_ms();
        intarkdb_batch_set(c2, keys, vals, N);
        double batch_ms = now_ms() - start_batch;
        double batch_rate = N * 1000.0 / batch_ms;
        intarkdb_disconnect_kv(&c2);

        printf("  Batch (%d)    : %.0f ops/sec (%.0f ms)\n", N, batch_rate, batch_ms);
        printf("  Speedup       : %.1fx\n", batch_rate / indiv_rate);
#endif
        printf("\n");
        fflush(stdout);
    }

    /* --- Teardown --- */
    intarkdb_disconnect_kv(&conn);
    intarkdb_close_kv(&db);
    system("rm -rf " TEST_DIR "/intarkdb");

    printf("============================================================\n");
    printf("  Test Suite Complete\n");
    printf("============================================================\n");
    return 0;
}
