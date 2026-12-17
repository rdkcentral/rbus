/*
 * If not stated otherwise in this file or this component's Licenses.txt file
 * the following copyright and licenses apply:
 *
 * Copyright 2016 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Async subscribe lifetime tests: unsubscribe / rbus_close while a subscribe request
 * or the async callback is in flight.
 *
 * Each test forks a provider and a consumer. The provider's subscribe handler is slow,
 * so the consumer's request stays in flight. A crash (or ASan error), a deadlock
 * (watchdog) or a failed check makes the consumer exit non-zero; a provider-side
 * subscription left active makes the provider exit non-zero.
 */
#include "gtest/gtest.h"

#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/wait.h>
#include <rbus.h>
#include "rbus_asyncsubscribe.h"

#define ASUB_EVENT1      "Device.AsyncSubGtest.Event1!"
#define ASUB_EVENT2      "Device.AsyncSubGtest.Event2!"
#define ASUB_REJECT      "Device.AsyncSubGtest.Reject!"
#define ASUB_NO_PROVIDER "Device.AsyncSubGtest.NoProvider!"
#define ASUB_NUM_EVENTS  3
#define ASUB_REJECT_IDX  2

#define ASUB_SUBSCRIBE_DELAY_MS 500  /* provider: keeps unrelated requests in flight */
#define ASUB_WATCHDOG_SECONDS   30
#define ASUB_DEADLOCK_EXIT      99

/* ---------------- provider (child process) ---------------- */

static char const* gAsubEvents[ASUB_NUM_EVENTS] = { ASUB_EVENT1, ASUB_EVENT2, ASUB_REJECT };
static int gAsubSubCount[ASUB_NUM_EVENTS];
static pthread_mutex_t gAsubProvLock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t gAsubProvStop = 0;
static int gAsubProviderEnteredFd = -1;
static int gAsubProviderReleaseFd = -1;
static int gAsubGateNextSubscribe;

static void asubProviderStop(int sig) { (void)sig; gAsubProvStop = 1; }

static rbusError_t asubEventSubHandler(rbusHandle_t handle, rbusEventSubAction_t action, const char* eventName,
    rbusFilter_t filter, int32_t interval, bool* autoPublish)
{
    int i;
    (void)handle; (void)filter; (void)interval;
    *autoPublish = false;
    for(i = 0; i < ASUB_NUM_EVENTS; i++)
        if(strcmp(eventName, gAsubEvents[i]) == 0)
            break;
    if(i == ASUB_NUM_EVENTS)
        return RBUS_ERROR_INVALID_INPUT;
    if(action == RBUS_EVENT_ACTION_SUBSCRIBE)
    {
        int gateRequest;
        pthread_mutex_lock(&gAsubProvLock);
        gateRequest = gAsubGateNextSubscribe;
        gAsubGateNextSubscribe = 0;
        pthread_mutex_unlock(&gAsubProvLock);
        if(gateRequest)
        {
            char entrySignal = 'e';
            char release;
            ssize_t n;
            do
                n = write(gAsubProviderEnteredFd, &entrySignal, 1);
            while(n < 0 && errno == EINTR && !gAsubProvStop);
            if(n != 1)
                return RBUS_ERROR_BUS_ERROR;
            do
                n = read(gAsubProviderReleaseFd, &release, 1);
            while(n < 0 && errno == EINTR && !gAsubProvStop);
            if(n != 1 || release != 'r')
                return RBUS_ERROR_BUS_ERROR;
        }
        else
            usleep(ASUB_SUBSCRIBE_DELAY_MS * 1000);
        if(i == ASUB_REJECT_IDX)
            return RBUS_ERROR_ACCESS_NOT_ALLOWED;
    }
    pthread_mutex_lock(&gAsubProvLock);
    gAsubSubCount[i] += (action == RBUS_EVENT_ACTION_SUBSCRIBE) ? 1 : -1;
    pthread_mutex_unlock(&gAsubProvLock);
    return RBUS_ERROR_SUCCESS;
}

/* returns the number of provider-side subscriptions still active */
static int asubProvider(int readyFd, bool gateSubscribe)
{
    rbusHandle_t handle;
    rbusDataElement_t elements[ASUB_NUM_EVENTS];
    char name[64];
    int i, leaked = 0, ticks = 0;

    signal(SIGTERM, asubProviderStop);
    memset(elements, 0, sizeof(elements));
    for(i = 0; i < ASUB_NUM_EVENTS; i++)
    {
        elements[i].name = (char*)gAsubEvents[i];
        elements[i].type = RBUS_ELEMENT_TYPE_EVENT;
        elements[i].cbTable.eventSubHandler = asubEventSubHandler;
    }
    snprintf(name, sizeof(name), "AsyncSubGtestProvider%d", getpid());
    if(rbus_open(&handle, name) != RBUS_ERROR_SUCCESS)
        return 100;
    if(rbus_regDataElements(handle, ASUB_NUM_EVENTS, elements) != RBUS_ERROR_SUCCESS)
    {
        rbus_close(handle);
        return 101;
    }
    if(write(readyFd, "r", 1) != 1)
        printf("asubProvider: failed to signal ready\n");
    if(!gateSubscribe)
        close(readyFd);

    while(!gAsubProvStop && ticks++ < 60 * 10)
    {
        usleep(100 * 1000);
        if(ticks % 10)
            continue;
        for(i = 0; i < ASUB_NUM_EVENTS; i++)
        {
            int active;
            pthread_mutex_lock(&gAsubProvLock);
            active = gAsubSubCount[i];
            pthread_mutex_unlock(&gAsubProvLock);
            if(active > 0)
            {
                rbusEvent_t event;
                rbusObject_t data;
                memset(&event, 0, sizeof(event));
                rbusObject_Init(&data, NULL);
                event.name = gAsubEvents[i];
                event.data = data;
                event.type = RBUS_EVENT_GENERAL;
                if(rbusEvent_Publish(handle, &event) != RBUS_ERROR_SUCCESS)
                    printf("asubProvider: rbusEvent_Publish %s failed\n", gAsubEvents[i]);
                rbusObject_Release(data);
            }
        }
    }

    pthread_mutex_lock(&gAsubProvLock);
    for(i = 0; i < ASUB_NUM_EVENTS; i++)
    {
        if(gAsubSubCount[i] != 0)
            printf("asubProvider: %s still has %d active subscription(s)\n", gAsubEvents[i], gAsubSubCount[i]);
        leaked += gAsubSubCount[i] < 0 ? -gAsubSubCount[i] : gAsubSubCount[i];
    }
    pthread_mutex_unlock(&gAsubProvLock);

    if(rbus_unregDataElements(handle, ASUB_NUM_EVENTS, elements) != RBUS_ERROR_SUCCESS)
        printf("asubProvider: rbus_unregDataElements failed\n");
    rbus_close(handle);
    return leaked;
}

/* ---------------- consumer (child process) ---------------- */

typedef enum { ASUB_CB_NONE, ASUB_CB_UNSUBSCRIBE, ASUB_CB_CLOSE, ASUB_CB_OPEN_CLOSE_OTHER } asubCallbackAction;

static pthread_mutex_t gAsubLock = PTHREAD_MUTEX_INITIALIZER;
static int gAsubCallbacks;
static int gAsubEventCount;
static int gAsubUnsubRc;
static int gAsubCloseDone;
static rbusError_t gAsubCloseRc;
static rbusError_t gAsubLastError;
static asubCallbackAction gAsubAction;
static int gAsubFailures;
static int gAsubConsumerEnteredFd = -1;
static int gAsubConsumerReleaseFd = -1;

#define ASUB_CHECK(cond) do { if(!(cond)) { printf("asubConsumer: check failed: %s (line %d)\n", #cond, __LINE__); gAsubFailures++; } } while(0)

static int asubGetCallbacks(void) { int r; pthread_mutex_lock(&gAsubLock); r = gAsubCallbacks; pthread_mutex_unlock(&gAsubLock); return r; }
static int asubGetEventCount(void) { int r; pthread_mutex_lock(&gAsubLock); r = gAsubEventCount; pthread_mutex_unlock(&gAsubLock); return r; }
static int asubGetUnsubRc(void) { int r; pthread_mutex_lock(&gAsubLock); r = gAsubUnsubRc; pthread_mutex_unlock(&gAsubLock); return r; }
static int asubGetCloseDone(void) { int r; pthread_mutex_lock(&gAsubLock); r = gAsubCloseDone; pthread_mutex_unlock(&gAsubLock); return r; }

static void asubWatchdog(int sig) { (void)sig; printf("asubConsumer: watchdog expired (deadlock)\n"); _exit(ASUB_DEADLOCK_EXIT); }

static int asubUnsubscribeEx(rbusHandle_t handle, char const* eventName)
{
    rbusEventSubscription_t sub;
    memset(&sub, 0, sizeof(sub));
    sub.eventName = eventName;
    return rbusEvent_UnsubscribeEx(handle, &sub, 1);
}

static int asubWaitForProviderHandler(void)
{
    char signal;
    ssize_t n;
    do
        n = read(gAsubConsumerEnteredFd, &signal, 1);
    while(n < 0 && errno == EINTR);
    return n == 1 && signal == 'e';
}

static int asubReleaseProviderHandler(void)
{
    char release = 'r';
    ssize_t n;
    do
        n = write(gAsubConsumerReleaseFd, &release, 1);
    while(n < 0 && errno == EINTR);
    return n == 1;
}

static void asubEventHandler(rbusHandle_t handle, rbusEvent_t const* event, rbusEventSubscription_t* subscription)
{
    (void)handle; (void)event; (void)subscription;
    pthread_mutex_lock(&gAsubLock);
    gAsubEventCount++;
    pthread_mutex_unlock(&gAsubLock);
}

static void asubAsyncHandler(rbusHandle_t handle, rbusEventSubscription_t* subscription, rbusError_t error)
{
    asubCallbackAction action;
    char eventName[128];

    snprintf(eventName, sizeof(eventName), "%s", subscription->eventName);
    pthread_mutex_lock(&gAsubLock);
    gAsubCallbacks++;
    gAsubLastError = error;
    action = gAsubAction;
    pthread_mutex_unlock(&gAsubLock);

    if(error != RBUS_ERROR_SUCCESS)
        return;
    if(action == ASUB_CB_UNSUBSCRIBE)
    {
        int rc = asubUnsubscribeEx(handle, eventName);
        pthread_mutex_lock(&gAsubLock);
        gAsubUnsubRc = rc;
        pthread_mutex_unlock(&gAsubLock);
    }
    else if(action == ASUB_CB_CLOSE)
    {
        rbusError_t rc = rbus_close(handle);
        pthread_mutex_lock(&gAsubLock);
        gAsubCloseRc = rc;
        gAsubCloseDone = 1;
        pthread_mutex_unlock(&gAsubLock);
    }
    else if(action == ASUB_CB_OPEN_CLOSE_OTHER)
    {
        rbusHandle_t other;
        char name[64];
        usleep(300 * 1000); /* the test thread enters rbus_close meanwhile */
        snprintf(name, sizeof(name), "AsyncSubGtestOther%d", getpid());
        if(rbus_open(&other, name) == RBUS_ERROR_SUCCESS)
            rbus_close(other);
    }
}

static void asubReset(asubCallbackAction action)
{
    pthread_mutex_lock(&gAsubLock);
    gAsubCallbacks = gAsubEventCount = 0;
    gAsubUnsubRc = -1;
    gAsubCloseDone = 0;
    gAsubCloseRc = RBUS_ERROR_BUS_ERROR;
    gAsubLastError = RBUS_ERROR_SUCCESS;
    gAsubAction = action;
    pthread_mutex_unlock(&gAsubLock);
}

static rbusHandle_t asubOpen(asubCallbackAction action)
{
    rbusHandle_t handle = NULL;
    char name[64];
    asubReset(action);
    snprintf(name, sizeof(name), "AsyncSubGtestConsumer%d", getpid());
    if(rbus_open(&handle, name) != RBUS_ERROR_SUCCESS)
    {
        printf("asubConsumer: rbus_open failed\n");
        _exit(102);
    }
    return handle;
}

static void asubWaitCallbacks(int count, int seconds)
{
    int i;
    for(i = 0; i < seconds * 10 && asubGetCallbacks() < count; i++)
        usleep(100 * 1000);
}

/* number of threads in this process */
static int asubThreadCount(void)
{
    char line[128];
    int threads = -1;
    FILE* f = fopen("/proc/self/status", "r");
    if(!f)
        return -1;
    while(fgets(line, sizeof(line), f))
        if(sscanf(line, "Threads: %d", &threads) == 1)
            break;
    fclose(f);
    return threads;
}

/* waits up to 'seconds' for the thread count to drop to 'expected' */
static int asubWaitThreadCount(int expected, int seconds)
{
    int i, n = asubThreadCount();
    for(i = 0; i < seconds * 10 && n != expected; i++)
    {
        usleep(100 * 1000);
        n = asubThreadCount();
    }
    return n;
}

static int asubUnsubscribeWhilePending(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_NO_PROVIDER, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    sleep(2);
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_NO_PROVIDER) == RBUS_ERROR_SUCCESS);
    sleep(2);
    ASUB_CHECK(asubGetCallbacks() == 0);
    rbus_close(h);
    return gAsubFailures;
}

static int asubUnsubscribeWhileInFlight(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    int i;
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    ASUB_CHECK(asubWaitForProviderHandler());
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_EVENT1) == RBUS_ERROR_SUCCESS);
    /* The provider request is still gated: both APIs must keep the cancelled key reserved. */
    ASUB_CHECK(rbusAsyncSubscribe_GetSubscription(h, ASUB_EVENT1, NULL));
    ASUB_CHECK(rbusEvent_Subscribe(h, ASUB_EVENT1, asubEventHandler, NULL, 0) == RBUS_ERROR_SUBSCRIPTION_ALREADY_EXIST);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUBSCRIPTION_ALREADY_EXIST);
    ASUB_CHECK(asubReleaseProviderHandler());
    /* the key is released only after the worker finishes cleanup */
    for(i = 0; i < 50 && rbusAsyncSubscribe_GetSubscription(h, ASUB_EVENT1, NULL); i++)
        usleep(100 * 1000);
    ASUB_CHECK(!rbusAsyncSubscribe_GetSubscription(h, ASUB_EVENT1, NULL));
    ASUB_CHECK(asubGetCallbacks() == 0);
    /* the cancelled subscription is gone, so subscribing again works */
    pthread_mutex_lock(&gAsubLock);
    gAsubEventCount = 0;
    pthread_mutex_unlock(&gAsubLock);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    ASUB_CHECK(asubGetCallbacks() == 1);
    sleep(2);
    ASUB_CHECK(asubGetEventCount() > 0);
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_EVENT1) == RBUS_ERROR_SUCCESS);
    rbus_close(h);
    return gAsubFailures;
}

static int asubUnsubscribeFromCallback(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_UNSUBSCRIBE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT2, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    sleep(3);
    ASUB_CHECK(asubGetCallbacks() == 1);
    ASUB_CHECK(asubGetUnsubRc() == RBUS_ERROR_SUCCESS);
    ASUB_CHECK(asubGetEventCount() == 0);
    rbus_close(h);
    return gAsubFailures;
}

static int asubErrorCallback(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    rbusError_t err;
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_REJECT, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    pthread_mutex_lock(&gAsubLock);
    err = gAsubLastError;
    pthread_mutex_unlock(&gAsubLock);
    ASUB_CHECK(asubGetCallbacks() == 1);
    ASUB_CHECK(err != RBUS_ERROR_SUCCESS);
    rbus_close(h);
    return gAsubFailures;
}

static void* asubCloseThread(void* handle);

static int asubCloseWhileInFlight(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    pthread_t thread;
    int i, createRc;

    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    ASUB_CHECK(asubWaitForProviderHandler());
    createRc = pthread_create(&thread, NULL, asubCloseThread, h);
    ASUB_CHECK(createRc == 0);
    if(createRc == 0)
    {
        /* Observe cancellation separately; GetSubscription still reserves the key. */
        for(i = 0; i < 50 && !rbusAsyncSubscribe_IsSubscriptionCancelled(h, ASUB_EVENT1, NULL); i++)
            usleep(10 * 1000);
        ASUB_CHECK(rbusAsyncSubscribe_IsSubscriptionCancelled(h, ASUB_EVENT1, NULL));
        ASUB_CHECK(asubGetCallbacks() == 0);
    }
    ASUB_CHECK(asubReleaseProviderHandler());
    if(createRc == 0)
        ASUB_CHECK(pthread_join(thread, NULL) == 0);
    else
        rbus_close(h);
    sleep(2);
    ASUB_CHECK(asubGetCallbacks() == 0);
    return gAsubFailures;
}

static int asubCloseFromCallback(void)
{
    int baseThreads = asubThreadCount();
    rbusHandle_t h = asubOpen(ASUB_CB_CLOSE);
    int threads, i;
    rbusError_t error, closeRc;
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT2, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    for(i = 0; i < 50 && !asubGetCloseDone(); i++)
        usleep(100 * 1000);
    ASUB_CHECK(asubGetCloseDone());
    if(!asubGetCloseDone())
        return gAsubFailures;
    pthread_mutex_lock(&gAsubLock);
    error = gAsubLastError;
    closeRc = gAsubCloseRc;
    pthread_mutex_unlock(&gAsubLock);
    ASUB_CHECK(asubGetCallbacks() == 1);
    ASUB_CHECK(error == RBUS_ERROR_SUCCESS);
    ASUB_CHECK(closeRc == RBUS_ERROR_SUCCESS);

    /* the last handle was closed from the callback: the retrier thread must exit by itself */
    threads = asubWaitThreadCount(baseThreads, 5);
    if(threads != baseThreads)
        printf("asubConsumer: %d threads after close, expected %d\n", threads, baseThreads);
    ASUB_CHECK(threads == baseThreads);

    /* and async subscribe must still work afterwards */
    h = asubOpen(ASUB_CB_NONE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    ASUB_CHECK(asubGetCallbacks() == 1);
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_EVENT1) == RBUS_ERROR_SUCCESS);
    rbus_close(h);
    return gAsubFailures;
}

#define ASUB_CONCURRENT_HANDLES 4

static void* asubCloseThread(void* handle)
{
    rbus_close((rbusHandle_t)handle);
    return NULL;
}

static int asubConcurrentClose(void)
{
    int round, i;
    for(round = 0; round < 5; round++)
    {
        rbusHandle_t handles[ASUB_CONCURRENT_HANDLES];
        pthread_t threads[ASUB_CONCURRENT_HANDLES];
        char name[64];

        asubReset(ASUB_CB_NONE);
        for(i = 0; i < ASUB_CONCURRENT_HANDLES; i++)
        {
            snprintf(name, sizeof(name), "AsyncSubGtestConcurrent%d_%d", getpid(), i);
            ASUB_CHECK(rbus_open(&handles[i], name) == RBUS_ERROR_SUCCESS);
            ASUB_CHECK(rbusEvent_SubscribeAsync(handles[i], ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
        }
        /* odd rounds close after the subscriptions completed (empty queue), even rounds while pending */
        if(round % 2)
            asubWaitCallbacks(ASUB_CONCURRENT_HANDLES, 10);
        for(i = 0; i < ASUB_CONCURRENT_HANDLES; i++)
            ASUB_CHECK(pthread_create(&threads[i], NULL, asubCloseThread, handles[i]) == 0);
        for(i = 0; i < ASUB_CONCURRENT_HANDLES; i++)
            ASUB_CHECK(pthread_join(threads[i], NULL) == 0);
    }
    return gAsubFailures;
}

static int asubCloseWhileCallbackCallsRbus(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_OPEN_CLOSE_OTHER);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    ASUB_CHECK(asubGetCallbacks() == 1);
    rbus_close(h); /* the callback is still running and calls rbus_open/rbus_close */
    return gAsubFailures;
}

/* ---------------- test driver ---------------- */

static void asubRunTest(int (*consumer)(void), bool gateSubscribe = false)
{
    int readyPipe[2];
    int releasePipe[2] = { -1, -1 };
    int consumerStatus = 0, providerStatus = 0;
    char ready = 0;
    pid_t provider, consumerPid;

    ASSERT_EQ(pipe(readyPipe), 0);
    if(gateSubscribe)
        ASSERT_EQ(pipe(releasePipe), 0);
    provider = fork();
    ASSERT_GE(provider, 0);
    if(provider == 0)
    {
        close(readyPipe[0]);
        if(gateSubscribe)
        {
            close(releasePipe[1]);
            gAsubProviderEnteredFd = readyPipe[1];
            gAsubProviderReleaseFd = releasePipe[0];
            gAsubGateNextSubscribe = 1;
        }
        _exit(asubProvider(readyPipe[1], gateSubscribe));
    }
    close(readyPipe[1]);
    if(gateSubscribe)
        close(releasePipe[0]);
    if(read(readyPipe[0], &ready, 1) != 1)
        ready = 0;
    if(ready != 'r')
    {
        kill(provider, SIGTERM);
        waitpid(provider, &providerStatus, 0);
        if(gateSubscribe)
            close(releasePipe[1]);
        close(readyPipe[0]);
        FAIL() << "provider failed to start, status " << providerStatus;
    }

    consumerPid = fork();
    ASSERT_GE(consumerPid, 0);
    if(consumerPid == 0)
    {
        if(gateSubscribe)
        {
            gAsubConsumerEnteredFd = readyPipe[0];
            gAsubConsumerReleaseFd = releasePipe[1];
        }
        signal(SIGALRM, asubWatchdog);
        alarm(ASUB_WATCHDOG_SECONDS);
        _exit(consumer());
    }
    close(readyPipe[0]);
    if(gateSubscribe)
        close(releasePipe[1]);
    waitpid(consumerPid, &consumerStatus, 0);

    sleep(1); /* let pending unsubscribes reach the provider */
    kill(provider, SIGTERM);
    waitpid(provider, &providerStatus, 0);

    EXPECT_TRUE(WIFEXITED(consumerStatus)) << "consumer killed by signal "
        << (WIFSIGNALED(consumerStatus) ? strsignal(WTERMSIG(consumerStatus)) : "?");
    EXPECT_NE(WEXITSTATUS(consumerStatus), ASUB_DEADLOCK_EXIT) << "consumer deadlocked";
    EXPECT_EQ(WEXITSTATUS(consumerStatus), 0) << "consumer checks failed (see log)";
    EXPECT_TRUE(WIFEXITED(providerStatus));
    EXPECT_EQ(WEXITSTATUS(providerStatus), 0) << "provider-side subscriptions left active";
}

TEST(rbusAsyncSubscribeLifetimeTest, unsubscribeWhilePending)
{
    asubRunTest(asubUnsubscribeWhilePending);
}

TEST(rbusAsyncSubscribeLifetimeTest, unsubscribeWhileRequestInFlight)
{
    asubRunTest(asubUnsubscribeWhileInFlight, true);
}

TEST(rbusAsyncSubscribeLifetimeTest, unsubscribeFromSuccessCallback)
{
    asubRunTest(asubUnsubscribeFromCallback);
}

TEST(rbusAsyncSubscribeLifetimeTest, errorCallback)
{
    asubRunTest(asubErrorCallback);
}

TEST(rbusAsyncSubscribeLifetimeTest, closeWhileRequestInFlight)
{
    asubRunTest(asubCloseWhileInFlight, true);
}

TEST(rbusAsyncSubscribeLifetimeTest, closeFromSuccessCallback)
{
    asubRunTest(asubCloseFromCallback);
}

TEST(rbusAsyncSubscribeLifetimeTest, concurrentCloseOfDifferentHandles)
{
    asubRunTest(asubConcurrentClose);
}

TEST(rbusAsyncSubscribeLifetimeTest, closeWhileCallbackCallsRbusOpen)
{
    asubRunTest(asubCloseWhileCallbackCallsRbus);
}
