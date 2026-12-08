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
 * Exercises rbusEvent_SubscribeAsync, including unsubscribe / rbus_close while a
 * subscribe request or the async callback is in flight.
 *
 * Start rbusAsyncSubscribeProvider first (its subscribe handler delays 500 ms by
 * default, which keeps the requests below in flight), then run this app.
 * Each test prints PASS/FAIL; a hang is reported by a watchdog as a deadlock.
 * Run under valgrind or an ASan build of librbus to catch use-after-free.
 *
 * Usage: rbusAsyncSubscribeConsumer [test_number]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <rbus.h>

#define EVENT1 "Device.AsyncSubTest.Event1!"
#define EVENT2 "Device.AsyncSubTest.Event2!"
#define EVENT3 "Device.AsyncSubTest.Event3!"
#define REJECT "Device.AsyncSubTest.Reject!"
#define NO_PROVIDER "Device.AsyncSubTest.NoProvider!"

#define IN_FLIGHT_MS 200   /* less than the provider's subscribe delay */
#define WATCHDOG_SECONDS 20

typedef enum
{
    CB_NONE,
    CB_UNSUBSCRIBE,     /* unsubscribe from inside the success callback */
    CB_CLOSE,           /* rbus_close from inside the success callback */
    CB_OPEN_CLOSE_OTHER /* rbus_open/rbus_close another handle from inside the callback */
} CallbackAction;

typedef struct
{
    pthread_mutex_t lock;
    int callbacks;
    rbusError_t lastError;
    int events;
    int unsubscribeRc;
    CallbackAction action;
} TestState;

static TestState gState;
static int gPassed, gFailed;
static int gApiErrors;   /* unexpected API failures in the current test */
static char const* gCurrentTest = "";
static char detail[256];

static void resetState(CallbackAction action)
{
    pthread_mutex_lock(&gState.lock);
    gState.callbacks = 0;
    gState.lastError = RBUS_ERROR_SUCCESS;
    gState.events = 0;
    gState.unsubscribeRc = -1;
    gState.action = action;
    pthread_mutex_unlock(&gState.lock);
}

static int getCallbacks(void) { int v; pthread_mutex_lock(&gState.lock); v = gState.callbacks; pthread_mutex_unlock(&gState.lock); return v; }
static int getEvents(void) { int v; pthread_mutex_lock(&gState.lock); v = gState.events; pthread_mutex_unlock(&gState.lock); return v; }
static rbusError_t getLastError(void) { rbusError_t v; pthread_mutex_lock(&gState.lock); v = gState.lastError; pthread_mutex_unlock(&gState.lock); return v; }

static void result(int ok, char const* detail)
{
    if(gApiErrors)
        ok = 0;
    printf("[%s] %s: %s\n", ok ? "PASS" : "FAIL", gCurrentTest, detail);
    if(ok) gPassed++; else gFailed++;
}

static void watchdog(int sig)
{
    (void)sig;
    printf("[FAIL] %s: no progress in %d s (deadlock)\n", gCurrentTest, WATCHDOG_SECONDS);
    _exit(2);
}

static void startTest(char const* name)
{
    gCurrentTest = name;
    gApiErrors = 0;
    printf("\n=== %s ===\n", name);
    alarm(WATCHDOG_SECONDS);
}

static void eventHandler(rbusHandle_t handle, rbusEvent_t const* event, rbusEventSubscription_t* subscription)
{
    (void)handle;
    (void)subscription;
    pthread_mutex_lock(&gState.lock);
    gState.events++;
    pthread_mutex_unlock(&gState.lock);
    printf("consumer: event %s\n", event->name);
}

static int unsubscribeEx(rbusHandle_t handle, char const* eventName);

static void asyncHandler(rbusHandle_t handle, rbusEventSubscription_t* subscription, rbusError_t error)
{
    CallbackAction action;
    char eventName[128];

    snprintf(eventName, sizeof(eventName), "%s", subscription->eventName);
    printf("consumer: async callback %s error=%d\n", eventName, error);

    pthread_mutex_lock(&gState.lock);
    gState.callbacks++;
    gState.lastError = error;
    action = gState.action;
    pthread_mutex_unlock(&gState.lock);

    if(error != RBUS_ERROR_SUCCESS)
        return;

    if(action == CB_UNSUBSCRIBE)
    {
        int rc = unsubscribeEx(handle, eventName);
        pthread_mutex_lock(&gState.lock);
        gState.unsubscribeRc = rc;
        pthread_mutex_unlock(&gState.lock);
    }
    else if(action == CB_CLOSE)
    {
        rbus_close(handle);
    }
    else if(action == CB_OPEN_CLOSE_OTHER)
    {
        rbusHandle_t other;
        usleep(300 * 1000); /* let the main thread enter rbus_close meanwhile */
        if(rbus_open(&other, "AsyncSubConsumerOther") == RBUS_ERROR_SUCCESS)
            rbus_close(other);
    }
}

static rbusHandle_t openHandle(char const* name)
{
    rbusHandle_t handle = NULL;
    int rc = rbus_open(&handle, name);
    if(rc != RBUS_ERROR_SUCCESS)
    {
        printf("consumer: rbus_open %s failed: %d\n", name, rc);
        exit(1);
    }
    return handle;
}

static int waitForCallbacks(int count, int seconds)
{
    int i;
    for(i = 0; i < seconds * 10 && getCallbacks() < count; i++)
        usleep(100 * 1000);
    return getCallbacks() >= count;
}

/* rbusEvent_UnsubscribeEx also cancels a pending async subscription;
   rbusEvent_Unsubscribe only removes active ones */
static int unsubscribeEx(rbusHandle_t handle, char const* eventName)
{
    rbusEventSubscription_t sub;
    memset(&sub, 0, sizeof(sub));
    sub.eventName = eventName;
    return rbusEvent_UnsubscribeEx(handle, &sub, 1);
}

static void subscribeAsync(rbusHandle_t handle, char const* eventName)
{
    int rc = rbusEvent_SubscribeAsync(handle, eventName, eventHandler, asyncHandler, NULL, 0);
    if(rc != RBUS_ERROR_SUCCESS)
    {
        printf("consumer: rbusEvent_SubscribeAsync %s failed: %d\n", eventName, rc);
        gApiErrors++;
    }
}

/* 1. normal flow: success callback, events delivered, unsubscribe */
static void test_basic(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer1");
    startTest("1 basic async subscribe");
    resetState(CB_NONE);
    subscribeAsync(h, EVENT1);
    if(waitForCallbacks(1, 5) && getLastError() == RBUS_ERROR_SUCCESS)
    {
        sleep(3);
        result(getEvents() > 0 && rbusEvent_Unsubscribe(h, EVENT1) == RBUS_ERROR_SUCCESS,
            "subscribed, events received, unsubscribed");
    }
    else
        result(0, "no success callback");
    rbus_close(h);
}

/* 2. unsubscribe while the subscription is still pending (no provider yet) */
static void test_unsubscribe_pending(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer2");
    int rc;
    startTest("2 unsubscribe while pending (no provider)");
    resetState(CB_NONE);
    subscribeAsync(h, NO_PROVIDER);
    sleep(2);
    rc = unsubscribeEx(h, NO_PROVIDER);
    sleep(2);
    snprintf(detail, sizeof(detail), "unsubscribe rc=%d (expect 0), callbacks=%d (expect 0)", rc, getCallbacks());
    result(rc == RBUS_ERROR_SUCCESS && getCallbacks() == 0, detail);
    rbus_close(h);
}

/* 3. unsubscribe while the subscribe request is in flight (review: use-after-free) */
static void test_unsubscribe_in_flight(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer3");
    int rc, rc2;
    startTest("3 unsubscribe while request in flight");
    resetState(CB_NONE);
    subscribeAsync(h, EVENT1);
    usleep(IN_FLIGHT_MS * 1000);
    rc = unsubscribeEx(h, EVENT1);
    sleep(2);
    /* the cancelled subscription must be gone, so subscribing again must work */
    rc2 = rbusEvent_SubscribeAsync(h, EVENT1, eventHandler, asyncHandler, NULL, 0);
    waitForCallbacks(1, 5);
    snprintf(detail, sizeof(detail), "unsubscribe rc=%d, re-subscribe rc=%d (expect 0,0), callbacks=%d (expect 1)",
        rc, rc2, getCallbacks());
    result(rc == RBUS_ERROR_SUCCESS && rc2 == RBUS_ERROR_SUCCESS && getCallbacks() == 1, detail);
    if(unsubscribeEx(h, EVENT1) != RBUS_ERROR_SUCCESS)
        printf("consumer: cleanup unsubscribe %s failed\n", EVENT1);
    rbus_close(h);
}

/* 4. unsubscribe from inside the success callback (review comment 1) */
static void test_unsubscribe_in_callback(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer4");
    int rc;
    startTest("4 unsubscribe from success callback");
    resetState(CB_UNSUBSCRIBE);
    subscribeAsync(h, EVENT2);
    waitForCallbacks(1, 5);
    sleep(3);
    pthread_mutex_lock(&gState.lock);
    rc = gState.unsubscribeRc;
    pthread_mutex_unlock(&gState.lock);
    snprintf(detail, sizeof(detail), "unsubscribe rc=%d (expect 0), events after unsubscribe=%d (expect 0)", rc, getEvents());
    result(rc == RBUS_ERROR_SUCCESS && getEvents() == 0, detail);
    rbus_close(h);
}

/* 5. provider rejects the subscription: error callback (review comment 2) */
static void test_error_callback(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer5");
    startTest("5 error callback");
    resetState(CB_NONE);
    subscribeAsync(h, REJECT);
    result(waitForCallbacks(1, 5) && getLastError() != RBUS_ERROR_SUCCESS, "error reported in callback");
    rbus_close(h);
}

/* 6. rbus_close while the subscribe request is in flight (review: use-after-free) */
static void test_close_in_flight(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer6");
    startTest("6 rbus_close while request in flight");
    resetState(CB_NONE);
    subscribeAsync(h, EVENT3);
    usleep(IN_FLIGHT_MS * 1000);
    rbus_close(h);
    sleep(2);
    result(getCallbacks() == 0, "close returned, no callback for the closed handle");
}

/* 7. rbus_close from inside the success callback (review comment 3) */
static void test_close_in_callback(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer7");
    startTest("7 rbus_close from success callback");
    resetState(CB_CLOSE);
    subscribeAsync(h, EVENT3);
    waitForCallbacks(1, 5);
    sleep(2);
    result(getCallbacks() == 1, "handle closed from callback without crash");
}

/* 8. rbus_close while the callback calls rbus_open/rbus_close (review comment 4) */
static void test_close_during_callback(void)
{
    rbusHandle_t h = openHandle("AsyncSubConsumer8");
    startTest("8 rbus_close while callback calls rbus_open/rbus_close");
    resetState(CB_OPEN_CLOSE_OTHER);
    subscribeAsync(h, EVENT1);
    while(getCallbacks() == 0)
        usleep(10 * 1000);
    rbus_close(h); /* the callback is now sleeping, then takes gMutex in rbus_open */
    result(1, "no deadlock");
}

int main(int argc, char* argv[])
{
    typedef void (*TestFunc)(void);
    TestFunc tests[] = {
        test_basic, test_unsubscribe_pending, test_unsubscribe_in_flight, test_unsubscribe_in_callback,
        test_error_callback, test_close_in_flight, test_close_in_callback, test_close_during_callback
    };
    int numTests = (int)(sizeof(tests) / sizeof(tests[0]));
    int only = argc > 1 ? atoi(argv[1]) : 0;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if(pthread_mutex_init(&gState.lock, NULL) != 0)
    {
        printf("consumer: pthread_mutex_init failed\n");
        return 1;
    }
    signal(SIGALRM, watchdog);

    for(i = 0; i < numTests; i++)
        if(only == 0 || only == i + 1)
            tests[i]();
    alarm(0);

    printf("\nconsumer: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed ? 1 : 0;
}
