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
 * Provider for rbusAsyncSubscribeConsumer.
 *
 * The subscribe handler sleeps for a while (-s), so a consumer's async subscribe
 * request stays in flight long enough to unsubscribe or close the handle meanwhile.
 * It prints the number of active subscriptions per event, so leaked provider-side
 * subscriptions are visible.
 *
 * Usage: rbusAsyncSubscribeProvider [-s subscribe_delay_ms] [-t run_seconds]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <pthread.h>
#include <rbus.h>

#define NUM_EVENTS 4
#define REJECT_EVENT 3

static char const* gEventNames[NUM_EVENTS] = {
    "Device.AsyncSubTest.Event1!",
    "Device.AsyncSubTest.Event2!",
    "Device.AsyncSubTest.Event3!",
    "Device.AsyncSubTest.Reject!"   /* subscribe is always rejected */
};
static int gSubCount[NUM_EVENTS];
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static int gSubscribeDelayMs = 500;

static int findEvent(char const* name)
{
    int i;
    for(i = 0; i < NUM_EVENTS; i++)
        if(strcmp(name, gEventNames[i]) == 0)
            return i;
    return -1;
}

static rbusError_t eventSubHandler(rbusHandle_t handle, rbusEventSubAction_t action, const char* eventName,
    rbusFilter_t filter, int32_t interval, bool* autoPublish)
{
    int idx = findEvent(eventName);
    (void)handle;
    (void)filter;
    (void)interval;
    *autoPublish = false;

    if(idx < 0)
        return RBUS_ERROR_INVALID_INPUT;

    if(action == RBUS_EVENT_ACTION_SUBSCRIBE)
    {
        /* keep the consumer's async subscribe request in flight */
        usleep(gSubscribeDelayMs * 1000);
        if(idx == REJECT_EVENT)
        {
            printf("provider: rejecting subscribe %s\n", eventName);
            return RBUS_ERROR_ACCESS_NOT_ALLOWED;
        }
    }

    pthread_mutex_lock(&gLock);
    gSubCount[idx] += (action == RBUS_EVENT_ACTION_SUBSCRIBE) ? 1 : -1;
    printf("provider: %s %s -> active=%d\n",
        action == RBUS_EVENT_ACTION_SUBSCRIBE ? "subscribe" : "unsubscribe", eventName, gSubCount[idx]);
    pthread_mutex_unlock(&gLock);
    return RBUS_ERROR_SUCCESS;
}

int main(int argc, char *argv[])
{
    rbusHandle_t handle;
    rbusDataElement_t dataElements[NUM_EVENTS];
    int runSeconds = 120;
    int rc, i, opt;

    setvbuf(stdout, NULL, _IONBF, 0);
    while((opt = getopt(argc, argv, "s:t:")) != -1)
    {
        if(opt == 's')
            gSubscribeDelayMs = atoi(optarg);
        else if(opt == 't')
            runSeconds = atoi(optarg);
        else
        {
            printf("usage: %s [-s subscribe_delay_ms] [-t run_seconds]\n", argv[0]);
            return 1;
        }
    }

    memset(dataElements, 0, sizeof(dataElements));
    for(i = 0; i < NUM_EVENTS; i++)
    {
        dataElements[i].name = (char*)gEventNames[i];
        dataElements[i].type = RBUS_ELEMENT_TYPE_EVENT;
        dataElements[i].cbTable.eventSubHandler = eventSubHandler;
    }

    printf("provider: start (subscribe delay %d ms, run %d s)\n", gSubscribeDelayMs, runSeconds);

    rc = rbus_open(&handle, "AsyncSubscribeProvider");
    if(rc != RBUS_ERROR_SUCCESS)
    {
        printf("provider: rbus_open failed: %d\n", rc);
        return 1;
    }

    rc = rbus_regDataElements(handle, NUM_EVENTS, dataElements);
    if(rc != RBUS_ERROR_SUCCESS)
    {
        printf("provider: rbus_regDataElements failed: %d\n", rc);
        rbus_close(handle);
        return 1;
    }

    while(runSeconds-- > 0)
    {
        sleep(1);
        for(i = 0; i < NUM_EVENTS; i++)
        {
            int active;
            pthread_mutex_lock(&gLock);
            active = gSubCount[i];
            pthread_mutex_unlock(&gLock);
            if(active > 0)
            {
                rbusEvent_t event = {0};
                rbusObject_t data;
                rbusValue_t value;

                rbusValue_Init(&value);
                rbusValue_SetInt32(value, runSeconds);
                rbusObject_Init(&data, NULL);
                rbusObject_SetValue(data, "counter", value);

                event.name = gEventNames[i];
                event.data = data;
                event.type = RBUS_EVENT_GENERAL;
                rc = rbusEvent_Publish(handle, &event);
                if(rc != RBUS_ERROR_SUCCESS)
                    printf("provider: rbusEvent_Publish %s failed: %d\n", gEventNames[i], rc);

                rbusValue_Release(value);
                rbusObject_Release(data);
            }
        }
    }

    pthread_mutex_lock(&gLock);
    printf("provider: final active subscriptions:");
    for(i = 0; i < NUM_EVENTS; i++)
        printf(" %s=%d", gEventNames[i], gSubCount[i]);
    printf("\n");
    pthread_mutex_unlock(&gLock);

    rc = rbus_unregDataElements(handle, NUM_EVENTS, dataElements);
    if(rc != RBUS_ERROR_SUCCESS)
        printf("provider: rbus_unregDataElements failed: %d\n", rc);
    rbus_close(handle);
    printf("provider: exit\n");
    return 0;
}
