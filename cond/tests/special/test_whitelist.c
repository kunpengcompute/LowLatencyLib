/******************************************************************************
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * LowLatencyLib is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 ******************************************************************************/

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <time.h>

typedef struct {
    const char *thread_name;
    int ops_ok;
} wl_thread_arg_t;

static void *wl_worker(void *arg)
{
    wl_thread_arg_t *ta = (wl_thread_arg_t *)arg;

    if (pthread_setname_np(pthread_self(), ta->thread_name) != 0) {
        fprintf(stdout, "  Warning: setname '%s' failed\n", ta->thread_name);
    }

    pthread_cond_t cond;
    pthread_mutex_t mutex;

    int ret = pthread_mutex_init(&mutex, NULL);
    if (ret != 0) { ta->ops_ok = 0; return NULL; }

    ret = pthread_cond_init(&cond, NULL);
    if (ret != 0) { pthread_mutex_destroy(&mutex); ta->ops_ok = 0; return NULL; }

    pthread_mutex_lock(&mutex);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    ret = pthread_cond_timedwait(&cond, &mutex, &ts);
    pthread_mutex_unlock(&mutex);

    ta->ops_ok = (ret == 0 || ret == ETIMEDOUT) ? 1 : 0;

    pthread_cond_destroy(&cond);
    pthread_mutex_destroy(&mutex);

    return NULL;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <wl01|wl02|...|wl15>\n", argv[0]);
        fprintf(stderr, "\n  WL-01 ~ WL-12: exact/fuzzy match tests\n");
        fprintf(stderr, "  WL-13         : long whitelist list\n");
        fprintf(stderr, "  WL-14         : wildcard Thread*\n");
        fprintf(stderr, "  WL-15         : empty whitelist (all accelerated)\n");
        fprintf(stderr, "\n  Pass/fail is determined by run_all.sh via debug log analysis.\n");
        return 1;
    }

    const char *mode = argv[1];
    const char *main_name = NULL;
    const char *worker_names[8];
    int nworkers = 0;

    if (strcmp(mode, "wl01") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "worker";
    } else if (strcmp(mode, "wl02") == 0) {
        main_name = "test_thread";
        nworkers = 1; worker_names[0] = "test_thread";
    } else if (strcmp(mode, "wl03") == 0) {
        main_name = "other";
        nworkers = 1; worker_names[0] = "other";
    } else if (strcmp(mode, "wl04") == 0) {
        main_name = "th3";
        nworkers = 3; worker_names[0] = "th1"; worker_names[1] = "th2"; worker_names[2] = "th3";
    } else if (strcmp(mode, "wl05") == 0) {
        main_name = "th1";
        nworkers = 2; worker_names[0] = "th1"; worker_names[1] = "th2";
    } else if (strcmp(mode, "wl06") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "worker";
    } else if (strcmp(mode, "wl07") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "worker_123";
    } else if (strcmp(mode, "wl08") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "db_helper";
    } else if (strcmp(mode, "wl09") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "thread";
    } else if (strcmp(mode, "wl10") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "thrad";
    } else if (strcmp(mode, "wl11") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "worker_core";
    } else if (strcmp(mode, "wl12") == 0) {
        main_name = "main";
        nworkers = 1; worker_names[0] = "unknown";
    } else if (strcmp(mode, "wl13") == 0) {
        main_name = "A";
        nworkers = 1; worker_names[0] = "K";
    } else if (strcmp(mode, "wl14") == 0) {
        main_name = "ThreadMain";
        nworkers = 2; worker_names[0] = "ThreadWorker"; worker_names[1] = "OtherWorker";
    } else if (strcmp(mode, "wl15") == 0) {
        main_name = "Main";
        nworkers = 1; worker_names[0] = "Worker";
    } else {
        fprintf(stderr, "Unknown mode: %s\n", mode);
        return 1;
    }

    pthread_setname_np(pthread_self(), main_name);

    wl_thread_arg_t main_arg = { .thread_name = main_name };
    wl_worker(&main_arg);

    wl_thread_arg_t *worker_args = calloc(nworkers, sizeof(wl_thread_arg_t));
    pthread_t *threads = calloc(nworkers, sizeof(pthread_t));
    if (!worker_args || !threads) {
        free(worker_args); free(threads);
        return 1;
    }

    for (int i = 0; i < nworkers; i++) {
        worker_args[i].thread_name = worker_names[i];
        int ret = pthread_create(&threads[i], NULL, wl_worker, &worker_args[i]);
        if (ret != 0) {
            for (int j = 0; j < i; j++) pthread_join(threads[j], NULL);
            free(worker_args); free(threads);
            return 1;
        }
    }

    for (int i = 0; i < nworkers; i++) {
        pthread_join(threads[i], NULL);
    }

    int all_ok = main_arg.ops_ok;
    for (int i = 0; i < nworkers; i++) {
        if (!worker_args[i].ops_ok) all_ok = 0;
    }

    free(worker_args);
    free(threads);

    return all_ok ? 0 : 1;
}