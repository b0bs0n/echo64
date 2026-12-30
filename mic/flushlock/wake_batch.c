/* SPDX-License-Identifier: GPL-2.0-only */
/* Private to echo_mic_flushlock.c. Each stream has a distinct state and
 * destination. Model weights and the current PCM chunk are read-only. */
typedef struct {
    const LKModel *model;
    LKCoreState *state;
    const float *pcm;
    float *score;
} FLWakeJob;

static void fl_wake_step(FLWakeJob job, LKScratch *scratch) {
    *job.score = lk_conformer_step(job.model, job.state, scratch, job.pcm);
}

#ifndef FL_WAKE_HELPERS
#define FL_WAKE_HELPERS 0
#endif
#if FL_WAKE_HELPERS < 0 || FL_WAKE_HELPERS > 2
#error "FL_WAKE_HELPERS must be 0, 1 or 2"
#endif

#if FL_WAKE_HELPERS
#include <pthread.h>
#include <signal.h>

/* One pool per singleton engine. Create outside the audio loop. The caller
 * also drains jobs and waits for every score before touching any slot. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t go, done;
    pthread_t thread[FL_WAKE_HELPERS];
    LKScratch scratch[FL_WAKE_HELPERS];
    const FLWakeJob *jobs;
    int count, next, left, threads;
    bool stop;
} g_pool = {.mu = PTHREAD_MUTEX_INITIALIZER,
            .go = PTHREAD_COND_INITIALIZER,
            .done = PTHREAD_COND_INITIALIZER};

/* Enter and leave with mu held. No lock during inference. */
static void fl_pool_drain(LKScratch *scratch) {
    while (g_pool.next < g_pool.count) {
        FLWakeJob job = g_pool.jobs[g_pool.next++];
        pthread_mutex_unlock(&g_pool.mu);
        fl_wake_step(job, scratch);
        pthread_mutex_lock(&g_pool.mu);
        if (--g_pool.left == 0)
            pthread_cond_signal(&g_pool.done);
    }
}

static void *fl_pool_main(void *arg) {
    pthread_mutex_lock(&g_pool.mu);
    while (!g_pool.stop) {
        while (!g_pool.stop && g_pool.next == g_pool.count)
            pthread_cond_wait(&g_pool.go, &g_pool.mu);
        if (!g_pool.stop)
            fl_pool_drain(arg);
    }
    pthread_mutex_unlock(&g_pool.mu);
    return NULL;
}

static void fl_pool_start(void) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
        return;
    sigset_t all, old;
    sigfillset(&all);
    /* Keep process signals on the daemon's own threads. */
    if (pthread_attr_setstacksize(&attr, 512u * 1024u) == 0 &&
        pthread_sigmask(SIG_SETMASK, &all, &old) == 0) {
        while (g_pool.threads < FL_WAKE_HELPERS &&
               pthread_create(&g_pool.thread[g_pool.threads], &attr, fl_pool_main,
                              &g_pool.scratch[g_pool.threads]) == 0)
            g_pool.threads++;
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    pthread_attr_destroy(&attr);
}

static void fl_pool_stop(void) {
    pthread_mutex_lock(&g_pool.mu);
    g_pool.stop = true;
    pthread_cond_broadcast(&g_pool.go);
    pthread_mutex_unlock(&g_pool.mu);
    while (g_pool.threads > 0)
        pthread_join(g_pool.thread[--g_pool.threads], NULL);
    g_pool.stop = false;
}
#endif

static void fl_wake_run(const FLWakeJob *jobs, int count, LKScratch *scratch) {
#if FL_WAKE_HELPERS
    if (count > 1 && g_pool.threads > 0) {
        pthread_mutex_lock(&g_pool.mu);
        g_pool.jobs = jobs;
        g_pool.next = 0;
        g_pool.count = g_pool.left = count;
        pthread_cond_broadcast(&g_pool.go);
        fl_pool_drain(scratch);
        while (g_pool.left > 0)
            pthread_cond_wait(&g_pool.done, &g_pool.mu);
        g_pool.jobs = NULL;
        g_pool.count = g_pool.next = 0;
        pthread_mutex_unlock(&g_pool.mu);
        return;
    }
#endif
    for (int i = 0; i < count; i++)
        fl_wake_step(jobs[i], scratch);
}
