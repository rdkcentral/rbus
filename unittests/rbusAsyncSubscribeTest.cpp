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
#include <pthread.h>
#include <sys/wait.h>
#include <rbus.h>

#define ASUB_EVENT1      "Device.AsyncSubGtest.Event1!"
#define ASUB_EVENT2      "Device.AsyncSubGtest.Event2!"
#define ASUB_REJECT      "Device.AsyncSubGtest.Reject!"
#define ASUB_NO_PROVIDER "Device.AsyncSubGtest.NoProvider!"
#define ASUB_NUM_EVENTS  3
#define ASUB_REJECT_IDX  2

#define ASUB_SUBSCRIBE_DELAY_MS 500  /* provider: keeps the request in flight */
#define ASUB_IN_FLIGHT_MS       200  /* consumer: acts while the request is in flight */
#define ASUB_WATCHDOG_SECONDS   30
#define ASUB_DEADLOCK_EXIT      99

/* ---------------- provider (child process) ---------------- */

static char const* gAsubEvents[ASUB_NUM_EVENTS] = { ASUB_EVENT1, ASUB_EVENT2, ASUB_REJECT };
static int gAsubSubCount[ASUB_NUM_EVENTS];
static pthread_mutex_t gAsubProvLock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t gAsubProvStop = 0;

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
static int asubProvider(int readyFd)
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
static rbusError_t gAsubLastError;
static asubCallbackAction gAsubAction;
static int gAsubFailures;

#define ASUB_CHECK(cond) do { if(!(cond)) { printf("asubConsumer: check failed: %s (line %d)\n", #cond, __LINE__); gAsubFailures++; } } while(0)

static int asubGet(int* v) { int r; pthread_mutex_lock(&gAsubLock); r = *v; pthread_mutex_unlock(&gAsubLock); return r; }

static void asubWatchdog(int sig) { (void)sig; printf("asubConsumer: watchdog expired (deadlock)\n"); _exit(ASUB_DEADLOCK_EXIT); }

static int asubUnsubscribeEx(rbusHandle_t handle, char const* eventName)
{
    rbusEventSubscription_t sub;
    memset(&sub, 0, sizeof(sub));
    sub.eventName = eventName;
    return rbusEvent_UnsubscribeEx(handle, &sub, 1);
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
        rbus_close(handle);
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

static rbusHandle_t asubOpen(asubCallbackAction action)
{
    rbusHandle_t handle = NULL;
    char name[64];
    gAsubCallbacks = gAsubEventCount = 0;
    gAsubUnsubRc = -1;
    gAsubLastError = RBUS_ERROR_SUCCESS;
    gAsubAction = action;
    gAsubFailures = 0;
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
    for(i = 0; i < seconds * 10 && asubGet(&gAsubCallbacks) < count; i++)
        usleep(100 * 1000);
}

static int asubUnsubscribeWhilePending(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_NO_PROVIDER, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    sleep(2);
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_NO_PROVIDER) == RBUS_ERROR_SUCCESS);
    sleep(2);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 0);
    rbus_close(h);
    return gAsubFailures;
}

static int asubUnsubscribeWhileInFlight(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    usleep(ASUB_IN_FLIGHT_MS * 1000);
    ASUB_CHECK(asubUnsubscribeEx(h, ASUB_EVENT1) == RBUS_ERROR_SUCCESS);
    sleep(2);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 0);
    /* the cancelled subscription is gone, so subscribing again works */
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 1);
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
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 1);
    ASUB_CHECK(asubGet(&gAsubUnsubRc) == RBUS_ERROR_SUCCESS);
    ASUB_CHECK(asubGet(&gAsubEventCount) == 0);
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
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 1);
    ASUB_CHECK(err != RBUS_ERROR_SUCCESS);
    rbus_close(h);
    return gAsubFailures;
}

static int asubCloseWhileInFlight(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_NONE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    usleep(ASUB_IN_FLIGHT_MS * 1000);
    rbus_close(h);
    sleep(2);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 0);
    return gAsubFailures;
}

static int asubCloseFromCallback(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_CLOSE);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT2, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    sleep(2);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 1);
    return gAsubFailures;
}

static int asubCloseWhileCallbackCallsRbus(void)
{
    rbusHandle_t h = asubOpen(ASUB_CB_OPEN_CLOSE_OTHER);
    ASUB_CHECK(rbusEvent_SubscribeAsync(h, ASUB_EVENT1, asubEventHandler, asubAsyncHandler, NULL, 0) == RBUS_ERROR_SUCCESS);
    asubWaitCallbacks(1, 5);
    ASUB_CHECK(asubGet(&gAsubCallbacks) == 1);
    rbus_close(h); /* the callback is still running and calls rbus_open/rbus_close */
    return gAsubFailures;
}

/* ---------------- test driver ---------------- */

static void asubRunTest(int (*consumer)(void))
{
    int readyPipe[2];
    int consumerStatus = 0, providerStatus = 0;
    char ready = 0;
    pid_t provider, consumerPid;

    ASSERT_EQ(pipe(readyPipe), 0);
    provider = fork();
    ASSERT_GE(provider, 0);
    if(provider == 0)
    {
        close(readyPipe[0]);
        _exit(asubProvider(readyPipe[1]));
    }
    close(readyPipe[1]);
    if(read(readyPipe[0], &ready, 1) != 1)
        ready = 0;
    close(readyPipe[0]);
    if(ready != 'r')
    {
        kill(provider, SIGTERM);
        waitpid(provider, &providerStatus, 0);
        FAIL() << "provider failed to start, status " << providerStatus;
    }

    consumerPid = fork();
    ASSERT_GE(consumerPid, 0);
    if(consumerPid == 0)
    {
        signal(SIGALRM, asubWatchdog);
        alarm(ASUB_WATCHDOG_SECONDS);
        _exit(consumer());
    }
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
    asubRunTest(asubUnsubscribeWhileInFlight);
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
    asubRunTest(asubCloseWhileInFlight);
}

TEST(rbusAsyncSubscribeLifetimeTest, closeFromSuccessCallback)
{
    asubRunTest(asubCloseFromCallback);
}

TEST(rbusAsyncSubscribeLifetimeTest, closeWhileCallbackCallsRbusOpen)
{
    asubRunTest(asubCloseWhileCallbackCallsRbus);
}
