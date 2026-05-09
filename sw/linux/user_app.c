#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include "idma_common.h"

#include <sys/prctl.h>

#define DEVICE_FILE "/dev/idma"
#define BUFFER_SIZE (8*32*1024-1)   /* Depth of the stream design's FIFO. */
#define ITERATIONS  1000            /* Number of transfers to average */

/* Helper to calculate time difference in seconds */
double get_elapsed_time(struct timespec *start, struct timespec *end) {
    return (end->tv_sec - start->tv_sec) + 
           (end->tv_nsec - start->tv_nsec) / 1e9;
}

int main() {
    int fd;
    struct idma_ioctl_data tx_data;
    struct idma_ioctl_data rx_data;
    int job_id = 0;
    char *src_buf, *dst_buf;
    struct timespec start_time, end_time;
    double total_time = 0.0;

    /* Disable perf monitoring until benchmark. */
    prctl(PR_TASK_PERF_EVENTS_DISABLE, 0, 0, 0, 0);

    printf("[Benchmark] Opening DMA Driver...\n");
    fd = open(DEVICE_FILE, O_RDWR);
    if (fd < 0) {
        perror("Failed to open driver");
        return -1;
    }

    /* Allocate page-aligned memory. Attempt to align to 2MB for hugepage support. */
    src_buf = mmap(NULL, BUFFER_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_LOCKED | MAP_POPULATE, -1, 0);
    dst_buf = mmap(NULL, BUFFER_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_LOCKED | MAP_POPULATE, -1, 0);

    if (src_buf == MAP_FAILED || dst_buf == MAP_FAILED) {
        perror("HugeTLB mapping failed.");
        return -1;
    }

    if (mlock(src_buf, BUFFER_SIZE) != 0 || mlock(dst_buf, BUFFER_SIZE) != 0) {
        perror("mlock failed! (You might need to run as sudo or increase ulimit -l)");
    }

    /* Initialize with dummy data */
    memset(src_buf, 0xAB, BUFFER_SIZE);
    memset(dst_buf, 0x00, BUFFER_SIZE);

    /* Setup IOCTL Data */
    tx_data.src_ptr = (unsigned long)src_buf;
    tx_data.dst_ptr = 0; 
    tx_data.len = BUFFER_SIZE;
    tx_data.mode = MODE_MEM_TO_STREAM;
    tx_data.job_id = job_id++;

    rx_data.src_ptr = 0;
    rx_data.dst_ptr = (unsigned long)dst_buf; 
    rx_data.len = BUFFER_SIZE;
    rx_data.mode = MODE_STREAM_TO_MEM;
    rx_data.job_id = job_id++;

    printf("[Benchmark] Running %d iterations of %d bytes...\n", ITERATIONS, BUFFER_SIZE);

    /* WARM-UP RUN (Don't measure this one, ensures caches/TLB are hot) */
    if (ioctl(fd, IOCTL_DMA_SUBMIT_ASYNC, &tx_data) < 0) {
        perror("DMA IOCTL Failed during TX warm-up.");
        goto cleanup;
    };
    if (ioctl(fd, IOCTL_DMA_SUBMIT_ASYNC, &rx_data) < 0) {
        perror("DMA IOCTL Failed during RX warm-up.");
        goto cleanup;
    }

    printf("[Benchmark] Warm-up done.\n");

    /* ACTUAL BENCHMARK LOOP */
    /* Reenable perf counters. */
    prctl(PR_TASK_PERF_EVENTS_ENABLE, 0, 0, 0, 0);
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (int i = 0; i < ITERATIONS; i++) {
        tx_data.job_id = job_id++;
        if (ioctl(fd, IOCTL_DMA_SUBMIT_ASYNC, &tx_data) < 0) {
            perror("DMA IOCTL Failed during benchmark");
            goto cleanup;
        }

        rx_data.job_id = job_id++;
        if (ioctl(fd, IOCTL_DMA_SUBMIT_ASYNC, &rx_data) < 0) {
            perror("DMA IOCTL Failed during benchmark");
            goto cleanup;
        }
    }

    for (int i = 0; i < job_id; i=i+1) {
        if (ioctl(fd, IOCTL_DMA_WAIT, &i) < 0) {
            perror("Failed to wait for job.");
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &end_time);
    /* Benchmark done, disable for cleanup. */
    prctl(PR_TASK_PERF_EVENTS_DISABLE, 0, 0, 0, 0);

    /* Verify Data Integrity on the last run */
    if (memcmp(src_buf, dst_buf, BUFFER_SIZE) != 0) {
        printf("[Benchmark] ERROR: Data corruption detected during run!\n");
        goto cleanup;
    }

    /* Calculate Statistics */
    total_time = get_elapsed_time(&start_time, &end_time);
    
    /* Convert to Megabytes per second (MB/s) */
    double mb_transferred = (BUFFER_SIZE * 2 * ITERATIONS) / (1000.0 * 1000.0); // One iteration does both TX and RX, so two transfers.
    double mbps = mb_transferred / total_time;
    double avg_latency_us = (total_time / ITERATIONS) * 1e6;

    printf("\n--- DMA Benchmark Results ---\n");
    printf("Total Transfer:    %.2f MB\n", mb_transferred);
    printf("Total Time:        %.4f seconds\n", total_time);
    printf("Avg Latency:       %.2f microseconds / transfer\n", avg_latency_us);
    printf("Throughput:        %.2f MB/s\n", mbps);
    printf("-----------------------------\n");

cleanup:
    munmap(src_buf, BUFFER_SIZE);
    munmap(dst_buf, BUFFER_SIZE);
    close(fd);
    return 0;
}
