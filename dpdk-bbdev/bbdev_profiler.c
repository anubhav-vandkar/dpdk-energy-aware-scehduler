/* bbdev_profiler.c  —  DPDK 23.11 LDPC channel coding profiler
 *
 * Measures CPU cost of 5G NR channel coding (LDPC encode) via the
 * DPDK bbdev software PMD (baseband_turbo_sw), across varying batch
 * sizes and code rates.
 *
 * Build:  make
 * Run:    sudo make run
 *
 * Output: results/bbdev/bbdev_profile.csv
 */

/* Must precede all includes to expose POSIX clock APIs */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include <rte_bbdev.h>
#include <rte_bbdev_op.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_cycles.h>

/* ── configuration ─────────────────────────────────────────────────────── */
#define DEV_ID 0
#define QUEUE_ID 0
#define NRUNS 1000
#define WARMUP 100
#define MAX_BATCH 256
#define TB_BYTES 1056    /* 8448 bits — one 5G NR transport block */

static const uint32_t BATCHES[] = {1, 4, 16, 64, 256};
static const double CR_VALS[] = {0.333, 0.500, 0.667, 0.833};
static const char *CR_LABELS[] = {"0.333","0.500","0.667","0.833"};
#define N_BATCHES (sizeof(BATCHES) / sizeof(BATCHES[0]))
#define N_CR (sizeof(CR_VALS) / sizeof(CR_VALS[0]))

/* ── globals ────────────────────────────────────────────────────────────── */
static struct rte_mempool *g_mbuf_pool = NULL;
static struct rte_mempool *g_op_pool = NULL;

/* ── RDTSC ──────────────────────────────────────────────────────────────── */
static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* ── init ───────────────────────────────────────────────────────────────── */
static int init(void)
{
    const char *args[] = {
        "bbdev_profiler",
        "-l", "0",
        "--no-pci",
        "--vdev", "baseband_turbo_sw",
        "--log-level", "lib.eal:error",
        "--log-level", "pmd.bb.turbo_sw:error",
    };
    int argc = sizeof(args) / sizeof(args[0]);

    if (rte_eal_init(argc, (char **)args) < 0) {
        fprintf(stderr, "EAL init failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    if (rte_bbdev_count() == 0) {
        fprintf(stderr, "No bbdev device found\n");
        return -1;
    }

    /* print capabilities */
    struct rte_bbdev_info info;
    rte_bbdev_info_get(DEV_ID, &info);
    printf("[bbdev] device: %s\n", info.dev_name);
    printf("[bbdev] capabilities:\n");
    for (const struct rte_bbdev_op_cap *c = info.drv.capabilities;
         c && c->type != RTE_BBDEV_OP_NONE; c++) {
        const char *name = "unknown";
        if (c->type == RTE_BBDEV_OP_LDPC_ENC) name = "LDPC_ENC";
        if (c->type == RTE_BBDEV_OP_LDPC_DEC) name = "LDPC_DEC";
        printf("[bbdev]   %s (type=%d)\n", name, c->type);
    }

    /* setup 1 queue */
    if (rte_bbdev_setup_queues(DEV_ID, 1, rte_socket_id()) < 0) {
        fprintf(stderr, "setup_queues failed\n");
        return -1;
    }

    struct rte_bbdev_queue_conf qc;
    memset(&qc, 0, sizeof(qc));
    qc.socket = rte_socket_id();
    qc.queue_size = 256;
    qc.op_type = RTE_BBDEV_OP_NONE;
    qc.priority = 0;

    int ret = rte_bbdev_queue_configure(DEV_ID, QUEUE_ID, &qc);
    if (ret < 0) {
        printf("[bbdev] OP_NONE failed (%d), trying LDPC_ENC...\n", ret);
        qc.op_type = RTE_BBDEV_OP_LDPC_ENC;
        ret = rte_bbdev_queue_configure(DEV_ID, QUEUE_ID, &qc);
        if (ret < 0) {
            fprintf(stderr,
                "queue_configure failed with both OP_NONE and LDPC_ENC"
                " (ret=%d)\n", ret);
            fprintf(stderr,
                "Run: grep -A5 'op_type' /usr/local/include/rte_bbdev.h"
                " to check valid types for your build.\n");
            return -1;
        }
        printf("[bbdev] queue configured: LDPC_ENC\n");
    } else {
        printf("[bbdev] queue configured: OP_NONE\n");
    }

    if (rte_bbdev_start(DEV_ID) < 0) {
        fprintf(stderr, "bbdev start failed\n");
        return -1;
    }

    /* mempools */
    g_mbuf_pool = rte_pktmbuf_pool_create(
        "mpool", 4096, 128, 0,
        RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
    if (!g_mbuf_pool) {
        fprintf(stderr, "mbuf pool failed\n");
        return -1;
    }

    g_op_pool = rte_bbdev_op_pool_create(
        "opool", RTE_BBDEV_OP_LDPC_ENC,
        MAX_BATCH * 4, 0, rte_socket_id());
    if (!g_op_pool) {
        fprintf(stderr, "op pool failed\n");
        return -1;
    }

    printf("[bbdev] init OK  tsc_hz=%"PRIu64"\n\n", rte_get_tsc_hz());
    return 0;
}

static int fill_op(struct rte_bbdev_enc_op *op, double code_rate)
{
    struct rte_bbdev_op_ldpc_enc *ldpc = &op->ldpc_enc;
    memset(ldpc, 0, sizeof(*ldpc));

    ldpc->basegraph = 1;
    ldpc->z_c = 384;
    ldpc->n_cb = 66 * 384;
    ldpc->q_m = 2;
    ldpc->n_filler = 0;
    ldpc->code_block_mode = RTE_BBDEV_CODE_BLOCK;

    uint32_t e = (uint32_t)((TB_BYTES * 8) / code_rate);
    ldpc->cb_params.e = e;

    ldpc->op_flags = RTE_BBDEV_LDPC_RATE_MATCH;  /* CRC attach optional */

    /* input mbuf */
    struct rte_mbuf *in = rte_pktmbuf_alloc(g_mbuf_pool);
    if (!in) { fprintf(stderr, "mbuf alloc fail (in)\n"); return -1; }
    void *data = rte_pktmbuf_append(in, TB_BYTES);
    memset(data, 0xAB, TB_BYTES);
    ldpc->input.data = in;
    ldpc->input.offset = 0;
    ldpc->input.length = TB_BYTES;

    /* output mbuf */
    struct rte_mbuf *out = rte_pktmbuf_alloc(g_mbuf_pool);
    if (!out) {
        rte_pktmbuf_free(in);
        fprintf(stderr, "mbuf alloc fail (out)\n");
        return -1;
    }
    rte_pktmbuf_append(out, e / 8 + 64);
    ldpc->output.data = out;
    ldpc->output.offset = 0;
    ldpc->output.length = 0;

    return 0;
}

static double profile(uint32_t batch, double cr, double *ops_sec_out)
{
    struct rte_bbdev_enc_op *ops[MAX_BATCH];
    struct rte_bbdev_enc_op *deq[MAX_BATCH];

    if (rte_bbdev_enc_op_alloc_bulk(g_op_pool, ops, batch) < 0) {
        fprintf(stderr, "op alloc failed batch=%u\n", batch);
        return -1.0;
    }
    for (uint32_t i = 0; i < batch; i++) {
        if (fill_op(ops[i], cr) < 0) return -1.0;
    }

    uint64_t total_cycles = 0, total_ops = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (int r = 0; r < NRUNS + WARMUP; r++) {
        uint64_t c0 = rdtsc();

        uint16_t sent = 0;
        while (sent < (uint16_t)batch)
            sent += rte_bbdev_enqueue_ldpc_enc_ops(
                DEV_ID, QUEUE_ID, ops + sent, batch - sent);

        uint16_t got = 0;
        while (got < (uint16_t)batch)
            got += rte_bbdev_dequeue_ldpc_enc_ops(
                DEV_ID, QUEUE_ID, deq + got, batch - got);

        uint64_t c1 = rdtsc();

        if (r >= WARMUP) {
            total_cycles += (c1 - c0);
            total_ops += batch;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    elapsed *= (double)NRUNS / (NRUNS + WARMUP);

    *ops_sec_out = total_ops / elapsed;

    for (uint32_t i = 0; i < batch; i++) {
        rte_pktmbuf_free(ops[i]->ldpc_enc.input.data);
        rte_pktmbuf_free(ops[i]->ldpc_enc.output.data);
    }
    rte_bbdev_enc_op_free_bulk(ops, batch);

    return (double)total_cycles / total_ops;
}

int main(void)
{
    printf("=== DPDK LDPC Profiler ===\n");
    printf("TB: %d bytes (%d bits)  runs: %d  warmup: %d\n\n",
           TB_BYTES, TB_BYTES * 8, NRUNS, WARMUP);

    if (init() < 0) {
        fprintf(stderr,
            "Hugepage fix:  echo 512 | sudo tee "
            "/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages\n");
        return 1;
    }

    mkdir("results", 0755);
    mkdir("results/bbdev", 0755);

    FILE *csv = fopen("results/bbdev/bbdev_profile.csv", "w");
    if (!csv) { perror("fopen"); return 1; }
    fprintf(csv, "operation,batch_size,code_rate,cycles_per_op, ops_per_sec,throughput_mbps,cpu_util_proxy\n");

    uint64_t hz = rte_get_tsc_hz();

    printf("%-8s  %-7s  %-14s  %-14s  %-12s  %s\n", "batch", "CR", "cycles/op", "ops/sec", "tput Mbps", "cpu_util");

    for (uint32_t bi = 0; bi < N_BATCHES; bi++) {
        uint32_t batch = BATCHES[bi];
        for (uint32_t ci = 0; ci < N_CR; ci++) {
            double cr = CR_VALS[ci];
            const char *cr_lbl = CR_LABELS[ci];

            double ops_sec = 0.0;
            double cyc_per_op = profile(batch, cr, &ops_sec);
            if (cyc_per_op < 0) continue;

            double tput_mbps = ops_sec * (TB_BYTES * 8) / 1e6;
            double cpu_util = (cyc_per_op * ops_sec) / (double)hz;
            if (cpu_util > 1.0) cpu_util = 1.0;

            fprintf(csv, "ldpc_enc,%u,%s,%.2f,%.2f,%.2f,%.4f\n", batch, cr_lbl, cyc_per_op, ops_sec, tput_mbps, cpu_util);

            printf("%-8u  %-7s  %-14.1f  %-14.1f  %-12.2f  %.4f\n", batch, cr_lbl, cyc_per_op, ops_sec, tput_mbps, cpu_util);
        }
    }

    fclose(csv);

    rte_eal_cleanup();
    return 0;
}