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
#define _GNU_SOURCE 1
#include "rbus_asyncsubscribe.h"
#include "rbus_log.h"
#include "rbus_handle.h"
#include <rtTime.h>
#include <rtList.h>
#include <rtMemory.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <errno.h>

#define ERROR_CHECK(CMD) \
{ \
  int err; \
  if((err=CMD) != 0) \
  { \
    RBUSLOG_ERROR("Error %d:%s running command " #CMD, err, strerror(err)); \
  } \
}
#define VERIFY_NULL(T) if(NULL == T){ return; }
#define LOCK() ERROR_CHECK(pthread_mutex_lock(&gRetrier->mutexQueue))
#define UNLOCK() ERROR_CHECK(pthread_mutex_unlock(&gRetrier->mutexQueue))


/*defined in rbus.c*/
void _subscribe_async_callback_handler(rbusHandle_t handle, rbusEventSubscription_t* subscription, rbusError_t error, uint32_t subscriptionId);
int _event_callback_handler(char const* objectName, char const* eventName, rbusMessage message, void* userData);
void rbusEventSubscription_free(void* p);

typedef struct AsyncSubscribeRetrier_t
{
    rtList items;
    pthread_cond_t condItemAdded;
    pthread_cond_t condItemDone;
    pthread_mutex_t mutexQueue;
    int isRunning;    /* worker thread is running */
    int stopping;     /* a thread is stopping (joining) the worker; only one does */
    int stopWhenIdle; /* a handle was closed from the worker thread; worker stops itself once the queue is empty */
    pthread_t threadId;
} AsyncSubscribeRetrier_t;

typedef struct AsyncSubscription_t
{
    rbusHandle_t handle;   /* kept separately so it can be read after the subscription is handed off */
    rbusEventSubscription_t* subscription;
    rbusMessage payload;
    int nextWaitTime;
    rtTime_t startTime;
    rtTime_t nextRetryTime;
    int inFlight;  /* worker is using this item while mutexQueue is released */
    int cancelled; /* removed while in flight; the worker frees it */
} AsyncSubscription_t;

/* Initialized once and never freed, so no thread can use a freed retrier.
   Only the worker thread is started and stopped. */
static AsyncSubscribeRetrier_t gRetrierObj;
static AsyncSubscribeRetrier_t* const gRetrier = &gRetrierObj;
static pthread_once_t gRetrierOnce = PTHREAD_ONCE_INIT;

static void rbusAsyncSubscribeRetrier_Init(void)
{
    pthread_mutexattr_t mattrib;
    pthread_condattr_t cattrib;

    rtList_Create(&gRetrier->items);

    ERROR_CHECK(pthread_mutexattr_init(&mattrib));
    ERROR_CHECK(pthread_mutexattr_settype(&mattrib, PTHREAD_MUTEX_ERRORCHECK));
    ERROR_CHECK(pthread_mutex_init(&gRetrier->mutexQueue, &mattrib));
    ERROR_CHECK(pthread_mutexattr_destroy(&mattrib));

    ERROR_CHECK(pthread_condattr_init(&cattrib));
    ERROR_CHECK(pthread_condattr_setclock(&cattrib, CLOCK_MONOTONIC));
    ERROR_CHECK(pthread_cond_init(&gRetrier->condItemAdded, &cattrib));
    ERROR_CHECK(pthread_cond_init(&gRetrier->condItemDone, &cattrib));
    ERROR_CHECK(pthread_condattr_destroy(&cattrib));
}

#define INIT() ERROR_CHECK(pthread_once(&gRetrierOnce, rbusAsyncSubscribeRetrier_Init))

static void rbusAsyncSubscribeRetrier_FreeSubscription(void *pitem)
{
    AsyncSubscription_t* sub = (AsyncSubscription_t*)pitem;
    if(!sub)
        return;
    if(sub->subscription)
        rbusEventSubscription_free(sub->subscription);
    rbusMessage_Release(sub->payload);
    free(pitem);
}

static int rbusAsyncSubscribeRetrier_CompareHandle(const void *pitem, const void *phandle)
{
    AsyncSubscription_t* item = (AsyncSubscription_t*)pitem;
    if((!item)||(!phandle)||item->inFlight)
        return 1;
    if(item->handle == phandle)
        return 0;
    else
        return 1;
}

static int rbusAsyncSubscribeRetrier_CompareSubscription(const void *pitem, const void *psub)
{
    AsyncSubscription_t* item = (AsyncSubscription_t*)pitem;
    rbusEventSubscription_t* sub = (rbusEventSubscription_t*)psub;
    if((!item)||(!sub))
        return 1;

    if (item->subscription && (item->subscription->handle == sub->handle) &&
        strcmp(item->subscription->eventName, sub->eventName) == 0 && 
        rbusFilter_Compare(item->subscription->filter, sub->filter) == 0)
        return 0;
    else
        return 1;
}

static int rbusAsyncSubscribeRetrier_DetermineNextSendTime(rtTime_t* nextSendTime)
{
    rtTime_t now;
    rtListItem li;
    char tbuff[200];

    //find the earliest nextRetryTime using nextSendTime to compare and store
    rtTime_Now(&now);
    rtTime_Later(&now, RBUS_SUBSCRIBE_MAXWAIT + 1000, nextSendTime);

    RBUSLOG_DEBUG("now=%s", rtTime_ToString(&now, tbuff));

    rtList_GetFront(gRetrier->items, &li);

    if(!li)
    {
        return 0;
    }

    while(li)
    {
        AsyncSubscription_t* item;
        rtListItem_GetData(li, (void**)&item);
        RBUSLOG_INFO("item=%s", rtTime_ToString(&item->nextRetryTime, tbuff));

        if(rtTime_Compare(&item->nextRetryTime, nextSendTime) < 0)
        {
          *nextSendTime = item->nextRetryTime;
        }

        rtListItem_GetNext(li, &li);
     }

    //if nextSendTime is past due, return 1 so the caller knows to send requests now
    if(rtTime_Compare(nextSendTime, &now) <= 0)
    {
        RBUSLOG_INFO("subs past due");
        return 1;
    }

#if 0
    //add a second to avoid doing a cond_timedwait for less then a second
    //this will essentially batch all items due between now and this next time
    rtTime_Later(nextSendTime, 1000, nextSendTime);
#endif
    RBUSLOG_INFO("subs due in %d miliseconds nextSendTime=%s",
                rtTime_Elapsed(&now, nextSendTime), 
                rtTime_ToString(nextSendTime, tbuff));

    return 0;//meaning there's nothing past due currently
}

/* Called with mutexQueue held when the worker is done with an in-flight item.
   item->subscription is still set only if the subscription was cancelled, so undo it
   on the provider if the provider had accepted it. Removes the item and advances li. */
static void rbusAsyncSubscribeRetrier_FinishItem(rtListItem* li, AsyncSubscription_t* item, bool providerSubscribed)
{
    rtListItem next;

    if(item->subscription && providerSubscribed)
    {
        UNLOCK();
        rbus_unsubscribeFromEvent(NULL, item->subscription->eventName, item->payload, false);
        LOCK();
    }
    item->inFlight = 0;
    ERROR_CHECK(pthread_cond_broadcast(&gRetrier->condItemDone));
    rtListItem_GetNext(*li, &next);
    rtList_RemoveItem(gRetrier->items, *li, rbusAsyncSubscribeRetrier_FreeSubscription);
    *li = next;
}

static void rbusAsyncSubscribeRetrier_SendSubscriptionRequests()
{
    rtListItem li;
    rtTime_t now;

    RBUSLOG_DEBUG("%s enter", __FUNCTION__);

    rtTime_Now(&now);

    LOCK();
    rtList_GetFront(gRetrier->items, &li);

    while(li)
    {
        AsyncSubscription_t* item = NULL;

        rtListItem_GetData(li, (void**)&item);

        if(rtTime_Compare(&item->nextRetryTime, &now) <= 0)
        {
            rbusCoreError_t coreerr;
            uint32_t elapsed;
            int providerError;
            rbusMessage response = NULL;
            uint32_t subscriptionId = 0;


            RBUSLOG_INFO("%s subscribing", item->subscription->eventName);

            item->inFlight = 1;
            UNLOCK();
            coreerr = rbus_subscribeToEventTimeout(NULL, item->subscription->eventName,
                        _event_callback_handler, item->payload, item->subscription, &providerError, 0, false, &response, false);
            LOCK();

            if(item->cancelled)
            {
                /* removed by another thread while unlocked; li and item are still valid
                   because inFlight prevented them from being freed */
                RBUSLOG_INFO("%s async subscription cancelled", item->subscription->eventName);
                if(response)
                    rbusMessage_Release(response);
                rbusAsyncSubscribeRetrier_FinishItem(&li, item, coreerr == RBUSCORE_SUCCESS);
                continue;
            }

            rtTime_Now(&now);

            elapsed = rtTime_Elapsed(&item->startTime, &now);

            if(coreerr == RBUSCORE_ERROR_ENTRY_NOT_FOUND &&  /*the only error that means provider not found yet*/
             elapsed < rbusHandle_FetchSubscribeTimeout(item->subscription->handle))    /*if we haven't timeout out yet*/
            {
                if(item->nextWaitTime == 0)
                    item->nextWaitTime = 1000; //miliseconds
                else
                    item->nextWaitTime *= 2;//just double the time

                //apply a limit to our doubling
                if(item->nextWaitTime > RBUS_SUBSCRIBE_MAXWAIT)
                  item->nextWaitTime = RBUS_SUBSCRIBE_MAXWAIT;

                //update nextRetryTime to nextWaitTime miliseconds from now, without exceeding subscribeTimeout
                if(elapsed + item->nextWaitTime < rbusHandle_FetchSubscribeTimeout(item->subscription->handle))
                {
                    rtTime_Later(&now, item->nextWaitTime, &item->nextRetryTime);
                }
                else
                {
                    //its possible to have the odd situation, based on how subscribeTimeout/subscribeMaxWait are configured, 
                    //where this final retry happens very close to the previous retry (e.g. ... wait 60, sub, wait 60, sub, wait 1, sub)
                    rtTime_Later(&item->startTime, rbusHandle_FetchSubscribeTimeout(item->subscription->handle), &item->nextRetryTime);
                }

                RBUSLOG_INFO("%s no provider. retry in %d ms with %d left",
                    item->subscription->eventName, 
                    rtTime_Elapsed(&now, &item->nextRetryTime), 
                    rbusHandle_FetchSubscribeTimeout(item->subscription->handle)- elapsed );
                item->inFlight = 0;
            }
            else
            {
                rbusError_t responseErr;

                if(coreerr == RBUSCORE_SUCCESS)
                {
                    if(response)
                        rbusMessage_GetUInt32(response, &subscriptionId);
                    RBUSLOG_INFO("%s subscribe retries succeeded", item->subscription->eventName);
                    responseErr = RBUS_ERROR_SUCCESS;
                    if(response)
                        rbusMessage_Release(response);
                }
                else
                {
                    if(coreerr == RBUSCORE_ERROR_ENTRY_NOT_FOUND)
                    {
                        RBUSLOG_INFO("%s all subscribe retries failed and no provider found", item->subscription->eventName);
                        RBUSLOG_WARN("EVENT_SUBSCRIPTION_FAIL_NO_PROVIDER_COMPONENT  %s", item->subscription->eventName);/*RDKB-33658-AC7*/
                        responseErr = RBUS_ERROR_TIMEOUT;
                    }
                    else if(providerError != RBUS_ERROR_SUCCESS)
                    {
                        RBUSLOG_INFO("%s subscribe retries failed due provider error %d", item->subscription->eventName, providerError);
                        RBUSLOG_WARN("EVENT_SUBSCRIPTION_FAIL_INVALID_INPUT  %s", item->subscription->eventName);/*RDKB-33658-AC9*/
                        responseErr = providerError;
                    }
                    else
                    {  
                        RBUSLOG_INFO("%s subscribe retries failed due to core error %d", item->subscription->eventName, coreerr);
                        responseErr = RBUS_ERROR_BUS_ERROR;
                    }
                    if(response)
                        rbusMessage_Release(response);
                }

                {
                    rbusEventSubscription_t* subscription = item->subscription;
                    UNLOCK();
                    /* takes ownership of the subscription through rbusAsyncSubscribe_DetachSubscription,
                       unless it was cancelled meanwhile */
                    _subscribe_async_callback_handler(item->handle, subscription, responseErr, subscriptionId);
                    LOCK();
                }
                rbusAsyncSubscribeRetrier_FinishItem(&li, item, coreerr == RBUSCORE_SUCCESS);
                continue;//li is already the next item so avoid GetNext below
            }
        }
        rtListItem_GetNext(li, &li);    
    }
    UNLOCK();
    RBUSLOG_DEBUG("%s exit", __FUNCTION__);
}

static void* AsyncSubscribeRetrier_threadFunc(void* data)
{
    (void)data;
    LOCK();
    while(gRetrier->isRunning)
    {
        rtTime_t nextSendTime;

        while(rbusAsyncSubscribeRetrier_DetermineNextSendTime(&nextSendTime))
        {
            UNLOCK();
            rbusAsyncSubscribeRetrier_SendSubscriptionRequests();
            LOCK();
        }

        /* if another thread is already stopping (joining) the worker, leave it to that thread */
        if(gRetrier->stopWhenIdle && gRetrier->isRunning && !gRetrier->stopping)
        {
            size_t size;
            rtList_GetSize(gRetrier->items, &size);
            if(size == 0)
            {
                /* a handle was closed from this thread's callback, so no other thread
                   can join it; stop here and let the thread clean itself up */
                gRetrier->isRunning = 0;
                gRetrier->stopWhenIdle = 0;
                ERROR_CHECK(pthread_detach(pthread_self()));
                break;
            }
        }

        if(gRetrier->isRunning)
        {
            char tbuff[200];
            rtTimespec_t ts;
            int err;

            RBUSLOG_DEBUG("timedwait until %s", rtTime_ToString(&nextSendTime, tbuff));
 
            err = pthread_cond_timedwait(&gRetrier->condItemAdded,
                                         &gRetrier->mutexQueue,
                                         rtTime_ToTimespec(&nextSendTime, &ts));
            if(err != 0 && err != ETIMEDOUT)
            {
                RBUSLOG_ERROR("Error %d:%s running command pthread_cond_timedwait", err, strerror(err));
            }

            RBUSLOG_DEBUG("waked up");
            //either we timed out or a new subscription was added
            //in either case, loop back to top and things will get handled properly
        }
    }
    UNLOCK();
    return NULL;
}

/* Called with mutexQueue held. */
static void rbusAsyncSubscribeRetrier_StartWorker()
{
    int err;
    if(gRetrier->isRunning || gRetrier->stopping)
        return; /* if stopping, the stopping thread restarts it for the queued items */
    gRetrier->isRunning = 1;
    gRetrier->stopWhenIdle = 0;
    err = pthread_create(&gRetrier->threadId, NULL, AsyncSubscribeRetrier_threadFunc, NULL);
    if(err != 0)
    {
        RBUSLOG_ERROR("Error %d:%s creating the async subscribe thread", err, strerror(err));
        gRetrier->isRunning = 0;
    }
}

/* Stops and joins the worker. Must not be called from the worker thread or with mutexQueue held.
   If several threads call this at once, only one stops the worker. */
static void rbusAsyncSubscribeRetrier_StopWorker()
{
    pthread_t threadId;
    size_t size;

    RBUSLOG_DEBUG("%s enter", __FUNCTION__);

    LOCK();
    rtList_GetSize(gRetrier->items, &size);
    if(size > 0 || !gRetrier->isRunning || gRetrier->stopping)
    {
        UNLOCK();
        return;
    }
    gRetrier->isRunning = 0;
    gRetrier->stopping = 1;
    threadId = gRetrier->threadId;
    ERROR_CHECK(pthread_cond_signal(&gRetrier->condItemAdded));
    UNLOCK();

    ERROR_CHECK(pthread_join(threadId, NULL));

    LOCK();
    gRetrier->stopping = 0;
    rtList_GetSize(gRetrier->items, &size);
    if(size > 0)
        rbusAsyncSubscribeRetrier_StartWorker(); /* subscriptions added while stopping */
    UNLOCK();

    RBUSLOG_DEBUG("%s exit", __FUNCTION__);
}

void rbusAsyncSubscribe_AddSubscription(rbusEventSubscription_t* subscription, rbusMessage payload)
{
    int rc;
    char tbuff[50];
    VERIFY_NULL(subscription);

    INIT();

    AsyncSubscription_t* item = rt_malloc(sizeof(struct AsyncSubscription_t));

    rbusMessage_Retain(payload);

    item->handle = subscription->handle;
    item->subscription = subscription;
    item->payload = payload;
    item->nextWaitTime = 0;
    item->inFlight = 0;
    item->cancelled = 0;

    rtTime_Now(&item->startTime);
    item->nextRetryTime = item->startTime; /*set to now also so we do our first sub immediately*/

    RBUSLOG_INFO("%s %s", subscription->eventName, rtTime_ToString(&item->startTime, tbuff));

    LOCK();
    rtList_PushBack(gRetrier->items, item, NULL);
    rbusAsyncSubscribeRetrier_StartWorker();
    UNLOCK();

    //wake up worker thread so it can process new item
    rc = pthread_cond_signal(&gRetrier->condItemAdded);
    (void)rc;
}

bool rbusAsyncSubscribe_RemoveSubscription(rbusEventSubscription_t* subscription)
{
    AsyncSubscription_t* item;
    bool sub_removed = false;
    if(subscription == NULL)
        return false;
    INIT();
    LOCK();
    item = rtList_Find(gRetrier->items, subscription, rbusAsyncSubscribeRetrier_CompareSubscription);
    if(item)
    {
        if(item->inFlight)
            item->cancelled = 1;/*the worker frees it when it is done with it*/
        else
            rtList_RemoveItemWithData(gRetrier->items, item, rbusAsyncSubscribeRetrier_FreeSubscription);
        sub_removed = true;
    }
    UNLOCK();
    return sub_removed;
}

static int rbusAsyncSubscribeRetrier_ComparePointer(const void *pitem, const void *psub)
{
    AsyncSubscription_t* item = (AsyncSubscription_t*)pitem;
    return (item && item->subscription == psub) ? 0 : 1;
}

bool rbusAsyncSubscribe_DetachSubscription(rbusEventSubscription_t* subscription)
{
    AsyncSubscription_t* item;
    bool detached = false;
    if(subscription == NULL)
        return false;
    INIT();
    LOCK();
    item = rtList_Find(gRetrier->items, subscription, rbusAsyncSubscribeRetrier_ComparePointer);
    if(item && !item->cancelled)
    {
        item->subscription = NULL;/*ownership passes to the caller*/
        detached = true;
    }
    UNLOCK();
    return detached;
}

bool rbusAsyncSubscribe_GetSubscription(rbusHandle_t handle, char const* eventName, rbusFilter_t filter)
{
    rbusEventSubscription_t sub = {0};
    bool sub_exist = false;

    INIT();
    sub.handle = handle;
    sub.eventName = eventName;
    sub.filter = filter;
    LOCK();
    if(rtList_Find(gRetrier->items, &sub, rbusAsyncSubscribeRetrier_CompareSubscription) != NULL)
    {
        sub_exist = true;
    }
    else
    {
        sub_exist = false;
    }
    UNLOCK();
    return sub_exist;
}

bool rbusAsyncSubscribe_IsSubscriptionCancelled(rbusHandle_t handle, char const* eventName, rbusFilter_t filter)
{
    rbusEventSubscription_t sub = {0};
    AsyncSubscription_t* item;
    bool cancelled;

    INIT();
    sub.handle = handle;
    sub.eventName = eventName;
    sub.filter = filter;
    LOCK();
    item = rtList_Find(gRetrier->items, &sub, rbusAsyncSubscribeRetrier_CompareSubscription);
    cancelled = item && item->cancelled;
    UNLOCK();
    return cancelled;
}

void rbusAsyncSubscribe_CloseHandle(rbusHandle_t handle)
{
    size_t size1, size;
    bool onWorker;

    INIT();

    RBUSLOG_DEBUG("%s", __FUNCTION__);

    LOCK();

    /* threadId is only valid while the worker is running or being stopped */
    onWorker = (gRetrier->isRunning || gRetrier->stopping) && pthread_equal(pthread_self(), gRetrier->threadId);

    rtList_GetSize(gRetrier->items, &size1);

    /* the worker may be using one of this handle's items while mutexQueue is released;
       cancel it and wait until the worker is done, so the handle is not used after
       rbus_close frees it. rbus_close calls this before taking any other lock, so the
       callback can still call rbus APIs. Don't wait when called from the worker itself
       (rbus_close inside the async subscribe callback), as that would never return; the
       worker does not use the handle after the callback. */
    for(;;)
    {
        rtListItem li;
        int busy = 0;
        rtList_GetFront(gRetrier->items, &li);
        while(li)
        {
            AsyncSubscription_t* item = NULL;
            rtListItem_GetData(li, (void**)&item);
            if(item && item->inFlight && item->handle == handle)
            {
                item->cancelled = 1;
                if(!onWorker)
                    busy = 1;
            }
            rtListItem_GetNext(li, &li);
        }
        if(!busy)
            break;
        ERROR_CHECK(pthread_cond_wait(&gRetrier->condItemDone, &gRetrier->mutexQueue));
    }

    //remove all items with this handle
    while(rtList_RemoveItemByCompare(gRetrier->items, handle,
                             rbusAsyncSubscribeRetrier_CompareHandle, rbusAsyncSubscribeRetrier_FreeSubscription) == RT_OK)
        ;

    //if list is empty, we can stop the worker
    rtList_GetSize(gRetrier->items, &size);

    /* called from the worker's own callback: it cannot join itself, so it stops itself
       once its current item is done and the queue is empty */
    if(onWorker)
        gRetrier->stopWhenIdle = 1;

    UNLOCK();

    RBUSLOG_INFO("removed %d pending async subscriptions.  %d subs left in list.", (int)(size1-size), (int)size);

    if(size == 0 && !onWorker)
    {
        RBUSLOG_INFO("all handles removed");
        rbusAsyncSubscribeRetrier_StopWorker();
    }
}
