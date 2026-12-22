/*
##########################################################################
# If not stated otherwise in this file or this component's LICENSE
# file the following copyright and licenses apply:
#
# Copyright 2016 RDK Management
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
##########################################################################
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "rtMessage.h"
#include "rtTime.h"
#include "rtCipher.h"
#include "rtDebug.h"
#include "rtLog.h"
#include "rtEncoder.h"
#include "rtError.h"
#include "rtMessageHeader.h"
#include "rtSocket.h"
#include "rtVector.h"
#include "rtConnection.h"
#include "rtAdvisory.h"
#include "rtrouter_diag.h"
#include "rtRoutingTree.h"
#include "rtMemory.h"
#include "rtrouteBase.h"
#include "rtString.h"
#include "rtm_discovery_api.h"
#include "local_benchmarking.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <cjson/cJSON.h>

#ifdef ENABLE_RDKLOGGER
#include "rdk_debug.h"
#endif

#ifdef INCLUDE_BREAKPAD
#ifdef RDKC_BUILD
#include "breakpadwrap.h"
#else
#include "breakpad_wrapper.h"
#endif
#endif


rtVector gClients;
rtVector gListeners;
rtVector gRoutes;
rtRoutingTree gRoutingTree;
rtList g_discovery_result = NULL;
int g_enable_traffic_monitor = 0;
int is_running = 1;

#ifdef ENABLE_ROUTER_BENCHMARKING
#define MAX_TIMESTAMP_ENTRIES 2000
static struct timespec g_entry_exit_timestamps[MAX_TIMESTAMP_ENTRIES][2];
static int g_timestamp_index;
#endif

#if WITH_SPAKE2
char* g_spake2_L = NULL;
char* g_spake2_w0 = NULL;
#endif

static void
rtRouted_SendAdvisoryMessage(rtConnectedClient* clnt, rtAdviseEvent event);

#if MSG_ROUNDTRIP_TIME
static void
rtRouted_TransactionTimingDetails(const rtMessageHeader* header_details)
{
  char time_buff[64] = {0};
  rtTime_t timestamp = {0};
  time_t boottime = 0;
  rtTime_t uptime = {0};

  if (!header_details)
      return;

  rtTime_Now(&uptime);
  boottime = time(NULL) - uptime.tv_sec; /* To calculate actual boot time of the device
                                            time(NULL) - Time since Epoch time(1st Jan 1970)
                                            uptime.tv_sec - Time since boot of device */
  rtLog_Info("=======================================================================");
  /* T* fields are stored as nanoseconds since boot. Convert to wall-clock time. */
  timestamp.tv_sec = (time_t)(header_details->T1 / 1000000000LL) + boottime;
  timestamp.tv_nsec = (long)(header_details->T1 % 1000000000LL);
  rtTime_ToString(&timestamp, time_buff);
  rtLog_Info("Consumer : %s", header_details->topic);
  rtLog_Info("Provider : %s", header_details->reply_topic);
  rtLog_Info("Time at which consumer sends the request to daemon     : %s", time_buff);
  memset(time_buff, 0, sizeof(time_buff));

  timestamp.tv_sec = (time_t)(header_details->T2 / 1000000000LL) + boottime;
  timestamp.tv_nsec = (long)(header_details->T2 % 1000000000LL);
  rtTime_ToString(&timestamp, time_buff);
  rtLog_Info("Time at which daemon receives the message from consumer: %s", time_buff);
  memset(time_buff, 0, sizeof(time_buff));

  timestamp.tv_sec = (time_t)(header_details->T3 / 1000000000LL) + boottime;
  timestamp.tv_nsec = (long)(header_details->T3 % 1000000000LL);
  rtTime_ToString(&timestamp, time_buff);
  rtLog_Info("Time at which daemon writes to provider socket         : %s", time_buff);
  memset(time_buff, 0, sizeof(time_buff));

  timestamp.tv_sec = (time_t)(header_details->T4 / 1000000000LL) + boottime;
  timestamp.tv_nsec = (long)(header_details->T4 % 1000000000LL);
  rtTime_ToString(&timestamp, time_buff);
  rtLog_Info("Time at which provider sends back the response         : %s", time_buff);
  memset(time_buff, 0, sizeof(time_buff));

  timestamp.tv_sec = (time_t)(header_details->T5 / 1000000000LL) + boottime;
  timestamp.tv_nsec = (long)(header_details->T5 % 1000000000LL);
  rtTime_ToString(&timestamp, time_buff);
  rtLog_Info("Time at which daemon received the response             : %s", time_buff);
  uint64_t delta_ns;
  int negative = 0;

  if (header_details->T5 >= header_details->T1)
  {
      delta_ns = header_details->T5 - header_details->T1;
      negative = 0;
  }
  else
  {
      delta_ns = header_details->T1 - header_details->T5;
      negative = 1;
  }

  long long sec = (long long)(delta_ns / 1000000000ULL);
  long long nsec = (long long)(delta_ns % 1000000000ULL);

  if (negative)
      rtLog_Info("Total duration           : -%lld.%09lld seconds", sec, nsec);
  else
      rtLog_Info("Total duration           : %lld.%09lld seconds", sec, nsec);
  rtLog_Info("=======================================================================");
}
#endif

static void
rtRouted_PrintHelp()
{
  printf("rtrouted [OPTIONS]...\n");
  printf("\t-f, --foreground          Run in foreground\n");
  printf("\t-d, --no-delay            Enabled debugging\n");
  printf("\t-l, --log-level <level>   Change logging level\n");
  printf("\t-r, --debug-route         Add a catch all route that dumps messages to stdout\n");
  printf("\t-s, --socket              [tcp://ip:port unix:///path/to/domain_socket]\n");
  printf("\t-h, --help                Print this help\n");
  exit(0);
}

static int validate_string(const char * ptr, int limit)
{
  int i;
  if(NULL == ptr)
    return -1;
  for(i = 0; i < limit; i++)
  {
    if((*ptr >= ' ') && (*ptr <= '~'))
    {
      ptr++;
      continue;
    }
    else if('\0' == *ptr)
      return 0;
    else
      return -1;
  }
  return -1; //string's larger than the limit.
}

static int
rtRouted_FileExists(char const* s)
{
  int ret;
  struct stat buf;

  if (!s || strlen(s) == 0) return 0;

  memset(&buf, 0, sizeof(buf));
  ret = stat(s, &buf);

  return ret == 0 ? 1 : 0;
}

static void
rtRouted_PrintClientInfo(rtConnectedClient* clnt)
{
  size_t i;

  if(NULL == clnt)
  {
    rtLog_Warn("client is NULL");
    return;
  }

  for (i = 0; i < rtVector_Size(gRoutes);)
  {
    rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);
    if (route->subscription && route->subscription->client == clnt)
    {
      rtLog_Warn("client identity:%s name:%s", clnt->ident,route->expression);
      break;
    }
    else
      i++;
  }
}

static rtError
rtRouted_ReadTextFile(char const* fname, char** content)
{
  FILE* pf;
  rtError err = RT_OK;
  size_t sz;
  *content = NULL;
  rtLog_Info("reading file %s", fname);
  pf = fopen(fname, "r");
  if (pf)
  {
    long fileSize = -1;
    if (fseek(pf, 0L, SEEK_END) == 0)
      fileSize = ftell(pf);
    if (fileSize < 0)
    {
      rtLog_Error("failed to get size of file %s. %s", fname, strerror(errno));
      fclose(pf);
      return RT_FAIL;
    }
    sz = (size_t)fileSize;
    rewind(pf);
    *content = rt_malloc(sz+1);
    if(fread(*content, 1, sz, pf) != sz)
    {
      free(*content);
      *content = NULL;
      rtLog_Error("failed to read file %s. %s", fname, strerror(errno));
      err = RT_FAIL;
    }
    else
    {
      (*content)[sz] = 0;
    }
    fclose(pf);
  }
  else
  {
    rtLog_Error("failed to open file %s. %s", fname, strerror(errno));
    err = RT_FAIL;
  }
  return err;
}

static rtError
rtRouted_ParseConfig(char const* fname)
{
  int i;
  int n = 0;
  char* buff = NULL;
  cJSON* json = NULL;
  cJSON* listeners = NULL;
  cJSON* loglevel = NULL;
#if WITH_SPAKE2
  cJSON* spake2plus = NULL;
#endif
  if (!fname || strlen(fname) == 0)
  {
    rtLog_Warn("cannot prase empty configuration file");
    return RT_FAIL;
  }

  rtLog_Debug("parsing configuration from file %s", fname);

  if((rtRouted_ReadTextFile(fname, &buff) != RT_OK) || (buff == NULL))
    return RT_FAIL;

  json = cJSON_Parse(buff);
  free(buff);

  if (!json)
  {
    rtLog_Error("Error parsing configuration file %s: %s", fname, cJSON_GetErrorPtr());
    return RT_FAIL;
  }
  else
  {
    listeners = cJSON_GetObjectItem(json, "listeners");
    if (listeners)
    {
      int indefinite_retry = 0;
      for (i = 0, n = cJSON_GetArraySize(listeners); i < n; ++i)
      {
        cJSON* item = cJSON_GetArrayItem(listeners, i);
        if (item)
        {
          cJSON* uri = cJSON_GetObjectItem(item, "uri");
          if (uri)
          {
            rtListener* listener = NULL;
            rtRouteBase_BindListener(uri->valuestring, 1, indefinite_retry, &listener);
            rtVector_PushBack(gListeners, listener);
            indefinite_retry  = 1;
          }
        }
      }
    }
#if WITH_SPAKE2
    spake2plus = cJSON_GetObjectItem(json, "spake2plus");
    if (spake2plus)
    {
      cJSON* item;

      rtLog_Info("parsing spake2 config");

      item = cJSON_GetObjectItem(spake2plus, "L");
      if(item)
      {
        if(strncmp(item->valuestring, "file:", 5) == 0)
        {
          if(rtRouted_ReadTextFile(item->valuestring+5, &g_spake2_L) != RT_OK)
            g_spake2_L = NULL;
        }
        else
        {
          int vlength = strlen(item->valuestring) + 1;
          g_spake2_L = rt_calloc(1, vlength);
          rtString_Copy(g_spake2_L, item->valuestring, vlength);
        }
      }

      item = cJSON_GetObjectItem(spake2plus, "w0");
      if(item)
      {
        if(strncmp(item->valuestring, "file:", 5) == 0)
        {
          if(rtRouted_ReadTextFile(item->valuestring+5, &g_spake2_w0) != RT_OK)
            g_spake2_w0 = NULL;

        }
        else
        {
          int w0Length = strlen(item->valuestring) + 1 ;
          g_spake2_w0 = rt_calloc(1, w0Length);
          rtString_Copy(g_spake2_w0, item->valuestring, w0Length);
        }
      }

      rtLog_Debug("g_spake2_L=%s", g_spake2_L ? g_spake2_L : "(null)");
      rtLog_Debug("g_spake2_w0=%s", g_spake2_w0 ? g_spake2_w0 : "(null)");

      if(g_spake2_L && g_spake2_w0)
      {
        rtLog_Info("spake2plus config valid");
      }
      else
      {
        rtLog_Warn("cannot enable spake2plus due to missing config param(s): %s",
          (!g_spake2_L && !g_spake2_w0) ? "L and w0" :
          (!g_spake2_L) ? "L" : "w0");
        if(g_spake2_L)
        {
          free(g_spake2_L);
          g_spake2_L = NULL;
        }
        if(g_spake2_w0)
        {
          free(g_spake2_w0);
          g_spake2_w0 = NULL;
        }
      }
    }
#endif

    loglevel = cJSON_GetObjectItem(json, "log_level");
    if(loglevel)
      rtLog_SetLevel(rtLogLevelFromString(loglevel->valuestring));

    cJSON_Delete(json);
  }
  return RT_OK;
}

static rtError
rtRouted_ClearRoute(rtRouteEntry* route);

static rtConnectedClient*
rtRouted_FindInboxOwner(char const* inbox)
{
  rtList routes = NULL;
  rtListItem item = NULL;

  if (!inbox || strstr(inbox, ".INBOX.") == NULL)
    return NULL;

  /* Resolve through the routing tree: a numeric instance ID can resolve to
   * a registered {i} node, even though its literal name is different.
   */
  rtRoutingTree_GetTopicRoutes(gRoutingTree, inbox, &routes);
  if (!routes)
    return NULL;

  rtList_GetFront(routes, &item);
  while (item)
  {
    rtTreeRoute* treeRoute = NULL;
    rtRouteEntry* route = NULL;
    rtListItem_GetData(item, (void**)&treeRoute);
    rtListItem_GetNext(item, &item);
    if (!treeRoute)
      continue;

    route = (rtRouteEntry*)treeRoute->route;
    if (route && route->subscription && route->subscription->client)
      return route->subscription->client;
  }

  return NULL;
}

static rtError
rtRouted_AddRoute(rtRouteMessageHandler handler, char const* exp, rtSubscription* subscription)
{
  rtError rc;

  if (strstr(exp, ".INBOX."))
  {
    rtConnectedClient* owner = rtRouted_FindInboxOwner(exp);
    if (owner && owner != subscription->client)
    {
      rtLog_Warn("Rejecting inbox route %s owned by another client", exp);
      free(subscription);
      return RT_ERROR_DUPLICATE_ENTRY;
    }
    if (owner == subscription->client)
    {
      free(subscription);
      return RT_OK;
    }
  }

  rtRouteEntry* route = (rtRouteEntry *) rt_calloc(1, sizeof(rtRouteEntry));
  route->subscription = subscription;
  route->message_handler = handler;
  rtString_Copy(route->expression, exp, RTMSG_MAX_EXPRESSION_LEN);
  rc = rtVector_PushBack(gRoutes, route);
  if (rc != RT_OK)
  {
    free(subscription);
    free(route);
    return rc;
  }

  rc = rtRoutingTree_AddTopicRoute(gRoutingTree, exp, (void *)route, 0/*ignfore duplicate entry*/);
  if (rc != RT_OK)
  {
    rtRouted_ClearRoute(route);
    return rc;
  }

  rtLog_Debug("AddRoute route=[%p] address=[%s] expression=[%s]", route, subscription->client->ident, exp);
  return RT_OK;
}

static bool
rtRouted_ShouldLimitLog(char const* pTopicExpression)
{
  static const int LOGGING_TIMELIMIT_DUP_ENTRY = 60000; /* 60s interval */
  static char storedTopicExp[RTMSG_MAX_EXPRESSION_LEN] = "";
  static rtTime_t storedTime = {0};
  rtTime_t currentTime = {0};

  if (strncmp(storedTopicExp, pTopicExpression, RTMSG_MAX_EXPRESSION_LEN) == 0)
  {
    int timeDiff = -2;
    rtTime_Now(&currentTime);
    timeDiff = rtTime_Elapsed (&storedTime, &currentTime);

    if (timeDiff >= LOGGING_TIMELIMIT_DUP_ENTRY)
    {
      rtTime_Now(&storedTime);
      return true;
    }

    return false;
  }
  else
  {
    rtTime_Now(&storedTime);
    snprintf(storedTopicExp, RTMSG_MAX_EXPRESSION_LEN - 1, "%s", pTopicExpression);
    return true;
  }
}

static rtError
rtRouted_AddAlias(char const* exp, rtRouteEntry * route)
{
  rtError rc = RT_OK;
  rtLog_Debug("AddAlias route=[%p] address=[%s] expression=[%s] alias=[%s]", route, route->subscription->client->ident, route->expression, exp);
  rc = rtRoutingTree_AddTopicRoute(gRoutingTree, exp, (void *)route, 1/*error if duplicate entry*/);
  if (RT_ERROR_DUPLICATE_ENTRY == rc)
    if (rtRouted_ShouldLimitLog(exp))
      rtLog_Warn("Rejecting Duplicate Registration of [%s] by [%s] thro [%s]", exp, route->expression, route->subscription->client->ident);

  return rc;
}

  static rtError
rtRouted_ClearRoute(rtRouteEntry * route)
{
  rtVector_RemoveItem(gRoutes, route, NULL);
  free(route->subscription);
  rtLog_Debug("Clearing route %s", route->expression);
  rtRoutingTree_RemoveRoute(gRoutingTree, (void*)route);
  free(route);
  return RT_OK;
}

static rtError
rtRouted_ClearClientRoutes(rtConnectedClient* clnt)
{
  size_t i;
  for (i = 0; i < rtVector_Size(gRoutes);)
  {
    rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);
    if (route->subscription && route->subscription->client == clnt)
      rtRouted_ClearRoute(route);
    else
      i++;
  }
  //rtRoutingTree_LogStats();
  return RT_OK;
}

static void
rtConnectedClient_Destroy(rtConnectedClient* clnt)
{
  rtRouted_ClearClientRoutes(clnt);

  if (clnt->fd != -1)
    close(clnt->fd);

  if (clnt->read_buffer)
    free(clnt->read_buffer);

  if (clnt->send_buffer)
    free(clnt->send_buffer);

#if WITH_SPAKE2
  if (clnt->cipher)
    rtCipher_Destroy(clnt->cipher);
  if (clnt->encryption_key)
    free(clnt->encryption_key);
  if (clnt->encryption_buffer)
    free(clnt->encryption_buffer);
#endif

  free(clnt);
}

static rtError
rtRouted_SendMessage(rtMessageHeader * request_hdr, rtMessage message, rtConnectedClient* skipClient)
{
  rtError ret = RT_OK;
  ssize_t bytes_sent;
  uint8_t* buffer = NULL;
  uint32_t size;
  rtConnectedClient * client = NULL;
  rtList list;
  rtListItem item;
  int found_dest = 0;

  rtMessage_ToByteArray(message, &buffer, &size);
  request_hdr->payload_length = size;

  /*Find the route to populate control_id field.*/
  rtRouteEntry *route = NULL;
  rtRoutingTree_GetTopicRoutes(gRoutingTree, request_hdr->topic, &list);
  if(list)
  {
    rtList_GetFront(list, &item);
    while(item)
    {
      rtTreeRoute* treeRoute;
      rtListItem_GetData(item, (void**)&treeRoute);
      rtListItem_GetNext(item, &item);
      route = treeRoute->route;
      if(route && route->subscription && route->subscription->client)
      {
        rtLog_Debug("SendMessage topic=%s expression=%s", request_hdr->topic, route->expression);
        found_dest = 1;
        request_hdr->control_data = route->subscription->id;
        client = route->subscription->client;
        if(client != skipClient)
        {
          rtMessageHeader_Encode(request_hdr, client->send_buffer);
          struct iovec send_vec[] = {{client->send_buffer, request_hdr->header_length}, {(void *)buffer, size}};
          struct msghdr send_hdr = {NULL, 0, send_vec, 2, NULL, 0, 0};
          do
          {
            bytes_sent = sendmsg(client->fd, &send_hdr, MSG_NOSIGNAL);
            if (bytes_sent == -1)
            {
              if (errno == EBADF)
                ret = rtErrorFromErrno(errno);
              else
              {
                rtLog_Warn("error forwarding message to client. %d %s", errno, strerror(errno));
                rtRouted_PrintClientInfo(client);
                if(skipClient)
                  rtRouted_PrintClientInfo(skipClient);
                ret = RT_FAIL;
              }
              break;
            }

          } while(0);
        }
      }
    }
  }
  if(!found_dest)
  {
    if(strcmp(request_hdr->topic, "_RTROUTED.ADVISORY"))
    {
      ret = RT_FAIL;
      rtLog_Warn("Could not find route to destination. Topic=%s ", request_hdr->topic);
    }
  }
  rtMessage_FreeByteArray(buffer);
  return ret;
}


rtError rtRouted_TrafficMonitorLog(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n, rtSubscription* subscription)
{
  static FILE* file = NULL;
  static int counter = 0;

  (void) sender;
  (void) subscription;

  if(!file)
  {
    int fd = open("/tmp/rtrouted_traffic_monitor",
                  O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                  S_IRUSR | S_IWUSR);
    if(fd < 0)
    {
      rtLog_Warn("Failed to open traffic monitor log: %s", strerror(errno));
      return RT_FAIL;
    }

    struct stat status;
    if(fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
       status.st_uid != geteuid() || status.st_nlink != 1 ||
       fchmod(fd, S_IRUSR | S_IWUSR) != 0)
    {
      rtLog_Warn("Refusing unsafe traffic monitor log file");
      close(fd);
      return RT_FAIL;
    }

    file = fdopen(fd, "a");
    if(!file)
    {
      rtLog_Warn("Failed to create traffic monitor stream: %s", strerror(errno));
      close(fd);
      return RT_FAIL;
    }
  }

  fprintf(file, "%d %s %s %s %s %d [",
    counter++,
    sender->inbox,
    subscription->client->inbox,
    hdr->topic,
    hdr->reply_topic,
    n);

  if(buff && n)
  {
    int i;
    int isprint = 0;
    for(i = 0; i < n; ++i)
    {
      if(buff[i] >= 32 && buff[i] <= 127)
      {
        if(!isprint)
        {
          isprint = 1;
          fprintf(file, "\"");
        }
        fprintf(file, "%c", buff[i]);
      }
      else
      {
        if(isprint)
        {
          isprint = 0;
          fprintf(file, "\"");
        }
        fprintf(file, " 0x%x ", buff[i]);
      }
    }
    if(isprint)
    {
      isprint = 0;
      fprintf(file, "\"");
    }
  }
  fprintf(file, "]\n");
  fflush(file);
  return RT_OK;
}

static rtError
rtRouted_ForwardMessage(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n, rtSubscription* subscription)
{
  ssize_t bytes_sent;

  if(1 == g_enable_traffic_monitor)
    rtRouted_TrafficMonitorLog(sender, hdr, buff, n, subscription);

  rtMessageHeader new_header;
  rtMessageHeader_Init(&new_header);
  new_header.version = hdr->version;
  new_header.header_length = hdr->header_length;
  new_header.sequence_number = hdr->sequence_number;
  new_header.control_data = subscription->id;
  new_header.payload_length = hdr->payload_length;
  new_header.topic_length = hdr->topic_length;
  new_header.flags = hdr->flags;
  rtString_Copy(new_header.topic, hdr->topic, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  if(hdr->flags & rtMessageFlags_Request)
  {
    if(!sender || sender->inbox[0] == '\0')
    {
      rtLog_Warn("Rejecting request forward without bound sender inbox");
      return RT_FAIL;
    }
    if (rtRouted_FindInboxOwner(sender->inbox) != sender)
    {
      rtLog_Warn("Rejecting request with non-owned sender inbox %s", sender->inbox);
      return RT_FAIL;
    }
    new_header.reply_topic_length = rtString_Copy(new_header.reply_topic, sender->inbox, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  }
  else
  {
    new_header.reply_topic_length = hdr->reply_topic_length;
    rtString_Copy(new_header.reply_topic, hdr->reply_topic, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  }

#ifdef MSG_ROUNDTRIP_TIME
  new_header.T1 = hdr->T1;
  new_header.T2 = hdr->T2;
  new_header.T3 = hdr->T3;
  new_header.T4 = hdr->T4;
  new_header.T5 = hdr->T5;
#endif

#ifdef WITH_SPAKE2
  if(hdr->flags & rtMessageFlags_Encrypted)
  {
    uint32_t decryptedLength;

    rtLog_Debug("received encrypted message: key=%p topic=%s", sender->encryption_key, hdr->topic);

    if(!sender->encryption_key)
    {
      rtLog_Info("no encryption key found, cannot decrypt message");
      return RT_FAIL;
    }

    if(rtCipher_DecryptWithKey( sender->encryption_key,
                                buff,
                                n,
                                sender->encryption_buffer,
                                RTMSG_CLIENT_READ_BUFFER_SIZE,
                                &decryptedLength ) != RT_OK)
    {
      rtLog_Error("failed to decrypt message");
      return RT_FAIL;
    }

    buff = sender->encryption_buffer;
    n = decryptedLength;
    new_header.payload_length = decryptedLength;
    new_header.flags &= ~rtMessageFlags_Encrypted;
  }

  /*since each client has a unique key we must re-encrypt using its key*/
  if(subscription->client->encryption_key)
  {
    uint32_t encryptedLength;

    rtLog_Debug("sending encrypted message");

    if(rtCipher_EncryptWithKey( subscription->client->encryption_key,
                                buff,
                                n,
                                subscription->client->encryption_buffer,
                                RTMSG_CLIENT_READ_BUFFER_SIZE,
                                &encryptedLength ) != RT_OK)
    {
      rtLog_Error("failed to encrypt message");
      return RT_FAIL;
    }
    buff = subscription->client->encryption_buffer;
    n = encryptedLength;
    new_header.payload_length = encryptedLength;
    new_header.flags |= rtMessageFlags_Encrypted;
  }
#endif

  rtMessageHeader_Encode(&new_header, subscription->client->send_buffer);

  //rtDebug_PrintBuffer("fwd header", (uint8_t*) buff, n);
  struct iovec send_vec[] = {{subscription->client->send_buffer, new_header.header_length}, {(void *)buff, (size_t)n}};
  struct msghdr send_hdr = {NULL, 0, send_vec, 2, NULL, 0, 0};

  bytes_sent = sendmsg(subscription->client->fd, &send_hdr, MSG_NOSIGNAL);
  if (bytes_sent == -1)
  {
    if (errno == EBADF)
    {
      return rtErrorFromErrno(errno);
    }
    else
    {
      rtLog_Warn("error forwarding message to client. %d %s", errno, strerror(errno));
      rtRouted_PrintClientInfo(subscription->client);
    }
    return RT_FAIL;
  }
  return RT_OK;
}

static void prep_reply_header_from_request(rtMessageHeader *reply, const rtMessageHeader *request)
{
  rtMessageHeader_Init(reply);
  reply->version = request->version;
  reply->header_length = request->header_length;
  reply->sequence_number = request->sequence_number;
  reply->flags = rtMessageFlags_Response;
  rtString_Copy(reply->topic, request->reply_topic, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  rtString_Copy(reply->reply_topic, request->topic, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  reply->topic_length = request->reply_topic_length;
  reply->reply_topic_length = request->topic_length;
#ifdef MSG_ROUNDTRIP_TIME
  reply->T1 = request->T1;
  reply->T2 = request->T2;
  reply->T3 = request->T3;
  reply->T4 = request->T4;
  reply->T5 = request->T5;
#endif
}

static rtError
rtRouted_SendSubscribeResponse(rtConnectedClient* sender, rtMessageHeader* hdr, rtMessage response)
{
  rtMessageHeader header;
  uint8_t* buffer = NULL;
  uint32_t size = 0;

  prep_reply_header_from_request(&header, hdr);
  rtMessage_ToByteArray(response, &buffer, &size);
  header.payload_length = size;
  rtMessageHeader_Encode(&header, sender->send_buffer);

  struct iovec send_vec[] = {{sender->send_buffer, header.header_length}, {(void *)buffer, size}};
  struct msghdr send_hdr = {NULL, 0, send_vec, 2, NULL, 0, 0};
  ssize_t sent = sendmsg(sender->fd, &send_hdr, MSG_NOSIGNAL);
  rtMessage_FreeByteArray(buffer);

  return sent == -1 ? RT_FAIL : RT_OK;
}

static void
rtRouted_OnMessageSubscribe(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  char const* expression = NULL;
  uint32_t route_id = 0;
  uint32_t i = 0;
  int32_t add_subscrption = 0;
  int bind_inbox = 0;
  rtMessage m;
  rtMessage response = NULL;
  rtError rc = RT_OK;

  if(RT_OK != rtMessage_FromBytes(&m, buff, n))
  {
    rtLog_Warn("Bad Subscribe message");
    rtLog_Warn("Sender %s", sender->ident);
    rc = RT_ERROR;
  }
  else
  {
    if((RT_OK == rtMessage_GetInt32(m, "add", &add_subscrption)) &&
       (RT_OK == rtMessage_GetString(m, "topic", &expression)) &&
       (RT_OK == rtMessage_GetInt32(m, "route_id", (int32_t *)&route_id)) &&
       (0 == validate_string(expression, RTMSG_MAX_EXPRESSION_LEN)))
    {
      if(1 == add_subscrption)
      {
        if (strstr(expression, ".INBOX.") && expression[strlen(expression) - 1] == '.')
          rc = RT_ERROR_INVALID_ARG;
        if (rc == RT_OK && strstr(expression, ".INBOX."))
        {
          rtConnectedClient* owner = rtRouted_FindInboxOwner(expression);
          if (owner && owner != sender)
          {
            rtLog_Warn("Rejecting inbox subscription %s from non-owner %s", expression, sender->ident);
            rc = RT_ERROR_DUPLICATE_ENTRY;
          }
          else if (!owner)
          {
            if (sender->inbox[0] != '\0' && 0 != strcmp(sender->inbox, expression))
            {
              rtLog_Warn("Rejecting second inbox subscription %s from client %s", expression, sender->ident);
              rc = RT_ERROR_DUPLICATE_ENTRY;
            }
            else
            {
              bind_inbox = sender->inbox[0] == '\0';
            }
          }
        }

        if(rc == RT_OK)
        {
          for (i = 0; i < rtVector_Size(gRoutes); i++)
          {
            rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);
            if (route->subscription && route->subscription->client == sender &&
                strstr(expression, ".INBOX.") && strcmp(route->expression, expression) == 0)
            {
              route->subscription->id = route_id;
              break;
            }
            if (route->subscription && (route->subscription->client == sender) && (route->subscription->id == route_id))
            {
              rc = rtRouted_AddAlias(expression, route);
              break;
            }
          }
          if(i == rtVector_Size(gRoutes))
          {
            rtSubscription* subscription = (rtSubscription *) rt_calloc(1, sizeof(rtSubscription));
            subscription->id = route_id;
            subscription->client = sender;
            rc = rtRouted_AddRoute(rtRouted_ForwardMessage, expression, subscription);
          }

          if (rc == RT_OK && bind_inbox)
          {
            rtString_Copy(sender->inbox, expression, RTMSG_HEADER_MAX_TOPIC_LENGTH);
            rtRouted_SendAdvisoryMessage(sender, rtAdviseClientConnect);
          }
        }
      }
      else
      {
        rc = RT_ERROR_INVALID_ARG;
        for (i = 0; i < rtVector_Size(gRoutes); i++)
        {
          rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);

          if(route->subscription && route->subscription->client == sender &&
             route->subscription->id == route_id)
          {
            if(0 == strncmp(route->expression, expression, RTMSG_MAX_EXPRESSION_LEN))
            {
              rtRouted_ClearRoute(route);
              rc = RT_OK;
            }
            else
              rc = rtRoutingTree_RemoveTopicRoute(gRoutingTree, expression, route);
            break;
          }
        }
        if(rc != RT_OK)
        {
          rtLog_Warn("Rejected unsubscribe for unowned topic %s from %s (route %u)",
                     expression, sender->ident, route_id);
        }
      }
    }
    else
    {
      rtLog_Warn("Bad subscription message from %s", sender->ident);
      rc = RT_ERROR_INVALID_ARG;
    }
  }
  rtMessage_Release(m);

  /* Send Response */
  if(hdr->flags & rtMessageFlags_Request)
  {
    rtMessage_Create(&response);
    rtMessage_SetInt32(response, "result", rc);
    if(RT_OK != rtRouted_SendSubscribeResponse(sender, hdr, response))
      rtLog_Info("%s() Response couldn't be sent.", __func__);
    rtMessage_Release(response);
  }
}

static void
rtRouted_OnMessageHello(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  char const* inbox = NULL;
  rtMessage m;
  rtError rc;

  if(RT_OK != rtMessage_FromBytes(&m, buff, n))
  {
    rtLog_Warn("Bad Hello message");
    rtLog_Warn("Sender %s", sender->ident);
    return;
  }

  if (RT_OK != rtMessage_GetString(m, "inbox", &inbox) || !inbox || inbox[0] == '\0' ||
      validate_string(inbox, RTMSG_HEADER_MAX_TOPIC_LENGTH) != 0 ||
      inbox[strlen(inbox) - 1] == '.' ||
      NULL == strstr(inbox, ".INBOX."))
  {
    rtLog_Warn("Bad Hello message: invalid inbox from %s", sender ? sender->ident : "unknown");
    rtMessage_Release(m);
    return;
  }

  rtConnectedClient* owner = rtRouted_FindInboxOwner(inbox);
  if (owner && owner != sender)
  {
    rtLog_Warn("Rejecting inbox %s owned by another client", inbox);
    rtMessage_Release(m);
    return;
  }

  if (sender->inbox[0] != '\0' && 0 != strcmp(sender->inbox, inbox))
  {
    rtLog_Warn("Rejecting second inbox %s from client %s", inbox, sender->ident);
    rtMessage_Release(m);
    return;
  }

  rtSubscription* subscription = (rtSubscription *) rt_malloc(sizeof(rtSubscription));
  if (!subscription)
  {
    rtLog_Warn("Failed to allocate subscription for inbox %s", inbox);
    rtMessage_Release(m);
    return;
  }

  subscription->id = 0;
  subscription->client = sender;
  rc = rtRouted_AddRoute(rtRouted_ForwardMessage, inbox, subscription);
  if (rc == RT_OK)
  {
     if (sender->inbox[0] == '\0')
     {
       rtString_Copy(sender->inbox, inbox, RTMSG_HEADER_MAX_TOPIC_LENGTH);
       rtRouted_SendAdvisoryMessage(sender, rtAdviseClientConnect);
     }
  }
  else
  {
    rtLog_Warn("Failed to add inbox route [%s] for [%s]: %d", inbox, sender->ident, rc);
  }

  rtMessage_Release(m);

  (void)hdr;
}

#ifdef MSG_ROUNDTRIP_TIME
static void
rtRouted_OnMessageTimeOut(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  rtMessage m;
  char const* topic = NULL;
  char const* reply_topic = NULL;
  rtMessageHeader header;

  if(RT_OK != rtMessage_FromBytes(&m, buff, n))
  {
    rtLog_Warn("Bad message");
    rtLog_Warn("Sender %s", sender->ident);
    return;
  }
  rtMessageHeader_Init(&header);
  rtMessage_GetUInt64(m, "T1", &header.T1);
  rtMessage_GetUInt64(m, "T2", &header.T2);
  rtMessage_GetUInt64(m, "T3", &header.T3);
  rtMessage_GetUInt64(m, "T4", &header.T4);
  rtMessage_GetUInt64(m, "T5", &header.T5);
  rtMessage_GetString(m, "topic", &topic);
  rtMessage_GetString(m, "reply_topic", &reply_topic);
  snprintf(header.topic, sizeof(header.topic), "%s", topic);
  snprintf(header.reply_topic, sizeof(header.reply_topic), "%s", reply_topic);
  rtLog_Info("Consumer exist but the request timed out");
  rtRouted_TransactionTimingDetails(&header);

  rtMessage_Release(m);
  (void)hdr;
}
#endif

static void
rtRouted_OnMessageDiscoverRegisteredComponents(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  uint32_t i = 0;
  rtMessage response = NULL;

  if((hdr->flags & rtMessageFlags_Request) && (RT_OK == rtMessage_Create(&response)))
  {
    int counter = 0, pass = 0;
    for (pass = 0; pass <= 1; pass ++)
    {
      for (i = 0; i < rtVector_Size(gRoutes); i++)
      {
        rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);
        if((route) && (strcmp(route->expression, "")) && ('_' != route->expression[0]))
        {
          if(pass == 0)
            counter++;
          else
            rtMessage_AddString(response, RTM_DISCOVERY_ITEMS, route->expression);
        }
      }
      if (pass == 0)
        rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, counter);
    }

    rtMessageHeader new_header;
    prep_reply_header_from_request(&new_header, hdr);
    if(RT_OK != rtRouted_SendMessage(&new_header, response, NULL))
      rtLog_Info("%s() Response couldn't be sent.", __func__);
    rtMessage_Release(response);
  }
  else
  {
    rtLog_Error("Cannot create response message to registered components.");
  }

  (void)sender;
  (void)buff;
  (void)n;
}

static void
rtRouted_OnMessageDiscoverWildcardDestinations(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  char const* expression = NULL;
  rtMessage m, response = NULL;

  if(RT_OK != rtMessage_FromBytes(&m, buff, n))
  {
    rtLog_Warn("Bad DiscoverWildcard message");
    rtLog_Warn("Sender %s", sender->ident);
    return;
  }

  if((hdr->flags & rtMessageFlags_Request) && (RT_OK == rtMessage_Create(&response)))
  {
    /*Construct the outbound message.*/
    if(RT_OK == rtMessage_GetString(m, RTM_DISCOVERY_EXPRESSION, &expression) && (NULL != expression) &&
        (0 == validate_string(expression, RTMSG_MAX_EXPRESSION_LEN)))
    {
      size_t count = 0;
      rtListItem item;
      rtMessage_SetInt32(response, RTM_DISCOVERY_RESULT, RT_OK);
      rtRoutingTree_ResolvePartialPath(gRoutingTree, expression, g_discovery_result);
      rtList_GetSize(g_discovery_result, &count);
      rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, (int32_t)count);
      rtList_GetFront(g_discovery_result, &item);
      while(item)
      {
        const char* topic = NULL;
        rtListItem_GetData(item, (void**)&topic);
        rtListItem_GetNext(item, &item);
        if(topic)
          rtMessage_AddString(response, RTM_DISCOVERY_ITEMS, topic);
      }
      rtList_RemoveAllItems(g_discovery_result, NULL);
    }
    else
    {
      rtMessage_SetInt32(response, RTM_DISCOVERY_RESULT, RT_ERROR);
      rtLog_Error("Bad discovery message.");
    }
    /* Send this message back to the requestor.*/
    rtMessageHeader new_header;
    prep_reply_header_from_request(&new_header, hdr);
    if(RT_OK != rtRouted_SendMessage(&new_header, response, NULL))
      rtLog_Info("%s() Response couldn't be sent.", __func__);
    rtMessage_Release(response);
  }
  else
    rtLog_Error("Cannot create response message to discovery.");

  rtMessage_Release(m);

  (void)sender;
}

static void
rtRouted_OnMessageDiscoverObjectElements(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  rtMessage m = NULL;
  rtMessage response = NULL;
  char const* expression = NULL;

  if(RT_OK != rtMessage_FromBytes(&m, buff, n))
  {
    rtLog_Warn("Bad DiscoverObjectElements message");
    rtLog_Warn("Sender %s", sender->ident);
    return;
  }

  if((hdr->flags & rtMessageFlags_Request) && (RT_OK == rtMessage_Create(&response)))
  {
    if(RT_OK == rtMessage_GetString(m, RTM_DISCOVERY_EXPRESSION, &expression) && (NULL != expression))
    {
      unsigned int i;
      rtList list;
      rtListItem item;
      size_t count = 0;
      int found = 0;
      rtRouteEntry* route = NULL;
      rtLog_Debug("ElementEnumeration expression=%s", expression);
      for (i = 0; i < rtVector_Size(gRoutes); i++)
      {
        route = (rtRouteEntry *) rtVector_At(gRoutes, i);
        if(0 == strncmp(expression, route->expression, RTMSG_MAX_EXPRESSION_LEN))
        {
          //rtLog_Debug("ElementEnumeration found route for expression=%s", expression);
          rtRoutingTree_GetRouteTopics(gRoutingTree, (void *)route, &list);
          //rtLog_Debug("ElementEnumeration route has %s", expression);
          found = 1;
          break;
        }
      }

      if(!found)
      {
        //rtLog_Debug("ElementEnumeration couldn't find route for expression=%s", expression);
        rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, 0);
      }
      else
      {
        rtList_GetSize(list, &count);
        rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, (int32_t)count);
        //rtLog_Debug("ElementEnumeration route has %d elements", (int32_t)count);

        rtList_GetFront(list, &item);
        while(item)
        {
          rtTreeTopic* treeTopic;
          rtListItem_GetData(item, (void**)&treeTopic);
          rtMessage_AddString(response, RTM_DISCOVERY_ITEMS, treeTopic->fullName);
          //rtLog_Debug("ElementEnumeration add element=%s", treeTopic->fullName);
          rtListItem_GetNext(item, &item);
        }
      }
      rtMessageHeader new_header;
      prep_reply_header_from_request(&new_header, hdr);
      if (RT_OK != rtRouted_SendMessage(&new_header, response, NULL))
        rtLog_Info("%s() Response couldn't be sent.", __func__);
    }
    rtMessage_Release(response);
  }
  else
    rtLog_Error("Cannot create response message to registered components.");
  rtMessage_Release(m);

  (void)sender;
  (void)hdr;
}

static void
rtRouted_OnMessageDiscoverElementObjects(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  rtMessage msgIn = NULL;
  rtMessage response = NULL;
  char const *expression = NULL;
  int i;

  if(RT_OK != rtMessage_FromBytes(&msgIn, buff, n))
  {
    rtLog_Warn("Bad DiscoverElementObjects message");
    rtLog_Warn("Sender %s", sender->ident);
    return;
  }

  if ((hdr->flags & rtMessageFlags_Request) && (RT_OK == rtMessage_Create(&response)))
  {
    int length = 0;
    if (RT_OK == rtMessage_GetInt32(msgIn, RTM_DISCOVERY_COUNT, &length) && (0 < length))
    {
      rtMessage_SetInt32(response, RTM_DISCOVERY_RESULT, RT_OK);
      for (i = 0; i < length; i++)
      {
        if (RT_OK == rtMessage_GetStringItem(msgIn, RTM_DISCOVERY_ITEMS, i, &expression) && (NULL != expression))
        {
          rtList routes;
          rtListItem item;
          int set = 0;
          rtRoutingTree_GetTopicRoutes(gRoutingTree, expression, &routes);
          if(routes)
          {
            size_t count;
            rtList_GetSize(routes, &count);

            rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, (int32_t)count);
            rtList_GetFront(routes, &item);
            while(item)
            {
              rtTreeRoute* treeRoute;
              rtRouteEntry *route;
              rtListItem_GetData(item, (void**)&treeRoute);
              rtListItem_GetNext(item, &item);
              route = treeRoute->route;
              if(route)
              {
                rtMessage_AddString(response, RTM_DISCOVERY_ITEMS, route->expression);
                set = 1;
              }
            }
          }
          if(!set)
          {
            rtMessage_SetInt32(response, RTM_DISCOVERY_COUNT, 0);
          }
        }
        else
        {
          rtLog_Warn("Bad trace request. Failed to extract element name.");
          rtMessage_Release(response); //This was contaminated because we already added a 'success' result to this message.
          if (RT_OK == rtMessage_Create(&response))
          {
            rtMessage_SetInt32(response, RTM_DISCOVERY_RESULT, RT_ERROR);
            break;
          }
          else
          {
            rtLog_Error("Cannot create response message to trace request");
            rtMessage_Release(msgIn);
            return;
          }
        }
      }
    }
    else
    {
      rtLog_Warn("Bad trace request. Could not get length / bad length.");
      rtMessage_SetInt32(response, RTM_DISCOVERY_RESULT, RT_ERROR);
    }

    rtMessageHeader new_header;
    prep_reply_header_from_request(&new_header, hdr);
    if (RT_OK != rtRouted_SendMessage(&new_header, response, NULL))
      rtLog_Info("Response to trace request couldn't be sent.");
    rtMessage_Release(response);
  }
  else
    rtLog_Error("Cannot create response message to trace request");
  rtMessage_Release(msgIn);

  (void)sender;
}

static void
rtRouted_OnMessageDiagnostics(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  rtMessage msg = NULL;
  const char * cmd = NULL;

  if (!sender || strncmp(sender->inbox, "rt_diag.", sizeof("rt_diag.") - 1) != 0)
  {
    rtLog_Warn("Rejected diagnostics: rt_diag client prefix is required");
    return;
  }

  if (RT_OK != rtMessage_FromBytes(&msg, buff, n))
  {
    rtLog_Warn("Invalid diagnostics message.");
    return;
  }

  if (RT_OK != rtMessage_GetString(msg, RTROUTER_DIAG_CMD_KEY, &cmd) || !cmd)
  {
    rtLog_Warn("Invalid diagnostics message: missing command.");
    rtMessage_Release(msg);
    return;
  }

  if (strcmp(cmd, RTROUTER_DIAG_CMD_HEARTBEAT) != 0)
  {
#if defined(__linux__) && defined(SO_PEERCRED)
    struct ucred credentials;
    socklen_t credentials_size = sizeof(credentials);
    if (sender->endpoint.ss_family != AF_UNIX ||
        getsockopt(sender->fd, SOL_SOCKET, SO_PEERCRED, &credentials, &credentials_size) != 0 ||
        credentials_size != sizeof(credentials) ||
        (credentials.uid != 0 && credentials.uid != geteuid()))
    {
      rtLog_Warn("Rejected administrative diagnostics: a Unix peer running as root or the broker user is required");
      rtMessage_Release(msg);
      return;
    }
#else
    rtLog_Warn("Rejected administrative diagnostics: Unix peer credential verification is unavailable");
    rtMessage_Release(msg);
    return;
#endif
  }

  if(0 == strncmp(RTROUTER_DIAG_CMD_ENABLE_VERBOSE_LOGS, cmd, sizeof(RTROUTER_DIAG_CMD_ENABLE_VERBOSE_LOGS)))
    rtLog_SetLevel(RT_LOG_DEBUG);
  else if(0 == strncmp(RTROUTER_DIAG_CMD_DISABLE_VERBOSE_LOGS, cmd, sizeof(RTROUTER_DIAG_CMD_DISABLE_VERBOSE_LOGS)))
    rtLog_SetLevel(RT_LOG_INFO);
  else if(0 == strncmp(RTROUTER_DIAG_CMD_LOG_ROUTING_STATS, cmd, sizeof(RTROUTER_DIAG_CMD_LOG_ROUTING_STATS)))
    rtRoutingTree_LogStats(gRoutingTree);
  else if(0 == strncmp(RTROUTER_DIAG_CMD_LOG_ROUTING_TOPICS, cmd, sizeof(RTROUTER_DIAG_CMD_LOG_ROUTING_TOPICS)))
    rtRoutingTree_LogTopicTree(gRoutingTree);
  else if(0 == strncmp(RTROUTER_DIAG_CMD_LOG_ROUTING_ROUTES, cmd, sizeof(RTROUTER_DIAG_CMD_LOG_ROUTING_ROUTES)))
    rtRoutingTree_LogRouteList(gRoutingTree);
  else if(0 == strncmp(RTROUTER_DIAG_CMD_ENABLE_TRAFFIC_MONITOR, cmd, sizeof(RTROUTER_DIAG_CMD_ENABLE_TRAFFIC_MONITOR)))
    g_enable_traffic_monitor = 1;
  else if(0 == strncmp(RTROUTER_DIAG_CMD_DISABLE_TRAFFIC_MONITOR, cmd, sizeof(RTROUTER_DIAG_CMD_DISABLE_TRAFFIC_MONITOR)))
    g_enable_traffic_monitor = 0;
  else if(0 == strncmp(RTROUTER_DIAG_CMD_ADD_NEW_LISTENER, cmd, sizeof(RTROUTER_DIAG_CMD_ADD_NEW_LISTENER)))
  {
    const char* socket = NULL;
    rtListener* listener = NULL;

    /* Get the socket */
    rtMessage_GetString(msg, RTROUTER_DIAG_CMD_VALUE, &socket);

    if (NULL != socket)
    {
      /* Have a log info for ref */
      rtLog_Info("Received request to listen additionally on %s", socket);

      if ((RT_OK == rtRouteBase_BindListener(socket, 1, 0, &listener)) && (NULL != listener))
      {
        rtLog_Warn("Updated rtrouted to listen additionally on %s", socket);
        rtVector_PushBack(gListeners, listener);
      }
    }
  }
  else if(0 == strncmp(RTROUTER_DIAG_CMD_HEARTBEAT, cmd, sizeof(RTROUTER_DIAG_CMD_HEARTBEAT)))
  {
    rtLog_Debug("rtrouted process is running fine");
  }
  else if(0 == strncmp(RTROUTER_DIAG_CMD_DUMP_BENCHMARKING_DATA, cmd, sizeof(RTROUTER_DIAG_CMD_DUMP_BENCHMARKING_DATA)))
  {
    benchmark_print_stats("diagnostics");
#ifdef ENABLE_ROUTER_BENCHMARKING
    printf("--- Start tainted packet timestamp dump (%d entries) ---\n", g_timestamp_index);
    int i;
    for(i = 0; i <= g_timestamp_index; i++)
      printf("Entry:  %ld sec, %ld ns. Exit:  %ld sec, %ld ns.\n",
          g_entry_exit_timestamps[i][0].tv_sec, g_entry_exit_timestamps[i][0].tv_nsec,
          g_entry_exit_timestamps[i][1].tv_sec, g_entry_exit_timestamps[i][1].tv_nsec);
    printf("--- End tainted packet timestamp dump ---\n");
#endif
  }
  else if(0 == strncmp(RTROUTER_DIAG_CMD_RESET_BENCHMARKING_DATA, cmd, sizeof(RTROUTER_DIAG_CMD_RESET_BENCHMARKING_DATA)))
  {
    benchmark_reset();
#ifdef ENABLE_ROUTER_BENCHMARKING
    g_timestamp_index = 0;
#endif
  }
  else if(0 == strncmp(RTROUTER_DIAG_CMD_SHUTDOWN, cmd, sizeof(RTROUTER_DIAG_CMD_SHUTDOWN)))
  {
    is_running = 0;
  }
  else
    rtLog_Error("Unknown diag command: %s", cmd);
  rtMessage_Release(msg);
  (void)sender;
  (void)hdr;
}

static void
rtRouted_SendAdvisoryMessage(rtConnectedClient* clnt, rtAdviseEvent event)
{
  rtMessage msg;
  rtMessageHeader hdr;

  rtMessage_Create(&msg);
  rtMessage_SetInt32(msg, RTMSG_ADVISE_EVENT, event);
  rtMessage_SetString(msg, RTMSG_ADVISE_INBOX, clnt->inbox);

  rtMessageHeader_Init(&hdr);
  hdr.topic_length = strlen(RTMSG_ADVISORY_TOPIC);
  rtString_Copy(hdr.topic, RTMSG_ADVISORY_TOPIC, RTMSG_HEADER_MAX_TOPIC_LENGTH);
  rtLog_Debug("Sending advisory message");
  if (RT_OK != rtRouted_SendMessage(&hdr, msg, clnt))
    rtLog_Info("Failed to send advisory");

  rtMessage_Release(msg);
}

#ifdef WITH_SPAKE2

static rtError
rtRouted_CreateSpake2CipherInstance(rtCipher** cipher)
{
  rtError err;
  rtMessage config;

  if(!g_spake2_L || !g_spake2_w0)
  {
    rtLog_Error("cannot create spake2 cipher without L and w0 config values");
    return RT_ERROR;
  }

  rtMessage_Create(&config);
  rtMessage_SetString(config, RT_CIPHER_SPAKE2_VERIFY_L, g_spake2_L);
  rtMessage_SetString(config, RT_CIPHER_SPAKE2_VERIFY_W0, g_spake2_w0);
  rtMessage_SetBool(config, RT_CIPHER_SPAKE2_IS_SERVER, true);

  err = rtCipher_CreateCipherSpake2Plus(cipher, config);

  rtMessage_Release(config);

  if(err != RT_OK)
  {
    *cipher = NULL;
    rtLog_Error("failed to initialize spake2 based cipher");
    //todo return error to client
  }
  return err;
}

static void
rtRouted_OnMessageKeyExchange(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff, int n)
{
  rtError err;
  rtMessage msg;
  const char * type = NULL;
  rtMessage response = NULL;

  (void)hdr;

  rtMessage_FromBytes(&msg, buff, n);

  err = rtMessage_GetString(msg, "type", &type);
  if (err != RT_OK || !type)
    return;

  if (strcmp(type, "spake2plus") == 0)
  {
    if (!sender->cipher)
    {
      if(rtRouted_CreateSpake2CipherInstance(&sender->cipher) != RT_OK)
        return;/*TODO: send error message back to client*/
    }

    if(RT_OK == rtCipher_RunKeyExchangeServer(sender->cipher, msg, &response, &sender->encryption_key))
    {
      if(response)
      {
        rtLog_Debug("sending key exchange response");
        rtMessageHeader new_header;
        prep_reply_header_from_request(&new_header, hdr);
        if(rtRouted_SendMessage(&new_header, response, NULL) != RT_OK)
          rtLog_Error("key exchange response couldn't be sent.");
        rtMessage_Release(response);
      }

      if(sender->encryption_key)
      {
        if(!sender->encryption_buffer)
        {
          sender->encryption_buffer = (uint8_t *) rt_malloc(RTMSG_CLIENT_READ_BUFFER_SIZE);
          memset(sender->encryption_buffer, 0, RTMSG_CLIENT_READ_BUFFER_SIZE);
          rtLog_Debug("key exchange complete");
        }
      }
    }
  }

  rtMessage_Release(msg);
}
#endif

static rtError
rtRouted_OnMessage(rtConnectedClient* sender, rtMessageHeader* hdr, uint8_t const* buff,
  int n, rtSubscription* not_unsed)
{
  (void) not_unsed;

  if (strcmp(hdr->topic, "_RTROUTED.INBOX.SUBSCRIBE") == 0)
  {
    rtRouted_OnMessageSubscribe(sender, hdr, buff, n);
  }
  else if (strcmp(hdr->topic, "_RTROUTED.INBOX.HELLO") == 0)
  {
    rtRouted_OnMessageHello(sender, hdr, buff, n);
  }
  else if (strcmp(hdr->topic, RTM_DISCOVER_REGISTERED_COMPONENTS) == 0)
  {
    rtRouted_OnMessageDiscoverRegisteredComponents(sender, hdr, buff, n);
  }
  else if (strcmp(hdr->topic, RTM_DISCOVER_WILDCARD_DESTINATIONS ) == 0)
  {
    rtRouted_OnMessageDiscoverWildcardDestinations(sender, hdr, buff, n);
  }
  else if(strcmp(hdr->topic, RTM_DISCOVER_OBJECT_ELEMENTS) == 0)
  {
    rtRouted_OnMessageDiscoverObjectElements(sender, hdr, buff, n);
  }
  else if (strcmp(hdr->topic, RTM_DISCOVER_ELEMENT_OBJECTS) == 0)
  {
    rtRouted_OnMessageDiscoverElementObjects(sender, hdr, buff, n);
  }
  else if (strcmp(hdr->topic, RTROUTER_DIAG_DESTINATION) == 0)
  {
    rtRouted_OnMessageDiagnostics(sender, hdr, buff, n);
  }
#ifdef WITH_SPAKE2
  else if (strcmp(hdr->topic, RTROUTED_KEY_EXCHANGE) == 0)
  {
    rtRouted_OnMessageKeyExchange(sender, hdr, buff, n);
  }
#endif
#ifdef MSG_ROUNDTRIP_TIME
  else if (strcmp(hdr->topic, RTROUTED_TRANSACTION_TIME_INFO) == 0)
  {
    rtRouted_OnMessageTimeOut(sender, hdr, buff, n);
  }
#endif
  else
  {
    rtLog_Info("no handler for message:%s", hdr->topic);
  }
  return RT_OK;
}

static void
rtConnectedClient_Init(rtConnectedClient* clnt, int fd, struct sockaddr_storage* remote_endpoint)
{
  clnt->fd = fd;
  clnt->state = rtConnectionState_ReadHeaderPreamble;
  clnt->bytes_read = 0;
  clnt->bytes_to_read = RTMESSAGEHEADER_PREAMBLE_LENGTH;
  clnt->read_buffer = (uint8_t *) rt_malloc(RTMSG_CLIENT_READ_BUFFER_SIZE);
  clnt->send_buffer = (uint8_t *) rt_malloc(RTMSG_CLIENT_READ_BUFFER_SIZE);
  memcpy(&clnt->endpoint, remote_endpoint, sizeof(struct sockaddr_storage));
  memset(clnt->read_buffer, 0, RTMSG_CLIENT_READ_BUFFER_SIZE);
  memset(clnt->send_buffer, 0, RTMSG_CLIENT_READ_BUFFER_SIZE);
  clnt->read_buffer_capacity = RTMSG_CLIENT_READ_BUFFER_SIZE;
#ifdef WITH_SPAKE2
  clnt->cipher = NULL;
  clnt->encryption_key = NULL;
  clnt->encryption_buffer = NULL;
#endif
  rtMessageHeader_Init(&clnt->header);
}

static void
rtRouter_DispatchMessageFromClient(rtConnectedClient* clnt)
{
  TRACKING_BOILERPLATE();
  int match_found = 0;
  int loop_safeguard = 0;
  rtRouteEntry * route;
  rtList list;
  rtListItem item;
#ifdef MSG_ROUNDTRIP_TIME
  static rtTime_t ts = {0};
#endif
  START_TRACKING();
dispatch:

  rtRoutingTree_GetTopicRoutes(gRoutingTree, clnt->header.topic, &list);
  if(list)
  {
    rtList_GetFront(list, &item);
    while(item)
    {
      rtTreeRoute* treeRoute;
      rtListItem_GetData(item, (void**)&treeRoute);
      rtListItem_GetNext(item, &item);
      if(treeRoute)
      {
        route = treeRoute->route;
        if(route)
        {
          rtError err = RT_OK;
          match_found = 1;
          STOP_TRACKING_v2();
#ifdef MSG_ROUNDTRIP_TIME
          if((clnt->header.flags & rtMessageFlags_Request))
          {
            rtTime_Now(&ts);
            clnt->header.T3 = (uint64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
          }
#endif
          rtLog_Debug("DispatchMessage topic=%s expression=%s", clnt->header.topic, route->expression);
          err = route->message_handler(clnt, &clnt->header, clnt->read_buffer +
              clnt->header.header_length, clnt->header.payload_length, route->subscription);
          if (err != RT_OK)
          {
            if (err == rtErrorFromErrno(EBADF))
              rtRouted_ClearClientRoutes(clnt);
          }
        }
      }
    }
  }
  if (!match_found && (0 == loop_safeguard))
  {
    rtLog_Debug("no client found for match:%s", clnt->header.topic);

    if(clnt->header.flags & rtMessageFlags_Request)
    {
      /*Turn this message around without the payload. Set the right error flag.*/
      rtString_Copy(clnt->header.topic, clnt->header.reply_topic, RTMSG_HEADER_MAX_TOPIC_LENGTH);
      clnt->header.flags &= ~rtMessageFlags_Request;
      clnt->header.flags |= (rtMessageFlags_Response | rtMessageFlags_Undeliverable);
      clnt->header.payload_length = 0;
      loop_safeguard = 1;
      goto dispatch;
      //rtConnection_SendErrorMessageToCaller(clnt->fd, &clnt->header);
    }
#ifdef MSG_ROUNDTRIP_TIME
    if((clnt->header.flags & rtMessageFlags_Request) || (clnt->header.flags & rtMessageFlags_Response))
    {
      rtLog_Info("Consumer does not exist");
      rtRouted_TransactionTimingDetails(&clnt->header);
    }
#endif
  }
}

static inline void
rtConnectedClient_Reset(rtConnectedClient *clnt)
{
  clnt->bytes_to_read = RTMESSAGEHEADER_PREAMBLE_LENGTH;
  clnt->bytes_read = 0;
  clnt->state = rtConnectionState_ReadHeaderPreamble;
  rtMessageHeader_Init(&clnt->header);
}

static char*
rtRouted_GetClientName(rtConnectedClient* clnt)
{
  size_t i = 0;
  char *clnt_name = NULL;

  if (!clnt)
    return NULL;

  i = rtVector_Size(gRoutes);

  while(i > 0)
  {
    i--;
    rtRouteEntry* route = (rtRouteEntry *) rtVector_At(gRoutes, i);
    if(route && (route->subscription) && (route->subscription->client)) {
      if(strcmp( route->subscription->client->ident, clnt->ident ) == 0) {
        clnt_name = route->expression;
        break;
      }
    }
  }
  return clnt_name;
}

static rtError
rtConnectedClient_Read(rtConnectedClient* clnt)
{
  ssize_t bytes_read;
  if (clnt->bytes_read > clnt->bytes_to_read)
  {
    rtLog_Warn("rtConnectedClient_Read: bytes_read=%zu > bytes_to_read=%zu",
               clnt->bytes_read, clnt->bytes_to_read);
    return RT_ERROR_INVALID_ARG;
  }
  if (clnt->bytes_to_read > clnt->read_buffer_capacity)
  {
    rtLog_Warn("rtConnectedClient_Read: requested size %zu exceeds buffer capacity %zu",
               clnt->bytes_to_read, clnt->read_buffer_capacity);
    return RT_ERROR_INVALID_ARG;
  }
  size_t bytes_to_read = clnt->bytes_to_read - clnt->bytes_read;
  if (bytes_to_read == 0)
  {
    /* Nothing left to read; avoid issuing a 0-length recv that would be
     * misinterpreted as EOF by the caller. */
    return RT_OK;
  }
#ifdef MSG_ROUNDTRIP_TIME
  rtTime_t daemon_request = {0};
  rtTime_t daemon_response = {0};
    if(clnt->header.flags & rtMessageFlags_Request)
    {
      rtTime_Now(&daemon_request);
      clnt->header.T2 = (uint64_t)daemon_request.tv_sec * 1000000000LL + daemon_request.tv_nsec;
    }
    if(clnt->header.flags & rtMessageFlags_Response)
    {
      rtTime_Now(&daemon_response);
      clnt->header.T5 = (uint64_t)daemon_response.tv_sec * 1000000000LL + daemon_response.tv_nsec;
    }
#endif

  bytes_read = recv(clnt->fd, &clnt->read_buffer[clnt->bytes_read], bytes_to_read, MSG_NOSIGNAL);
  if (bytes_read == -1)
  {
    rtError e = rtErrorFromErrno(errno);
    rtLog_Warn("read:%s", rtStrError(e));
    rtRouted_PrintClientInfo(clnt);
    return e;
  }

  if (bytes_read == 0)
  {
    rtLog_Debug("read zero bytes, stream closed");
    return RT_ERROR_STREAM_CLOSED;
  }

  clnt->bytes_read += bytes_read;

  switch (clnt->state)
  {
    case rtConnectionState_ReadHeaderPreamble:
    {
      // read version/length of header
      if (clnt->bytes_read == clnt->bytes_to_read)
      {
        uint8_t const* itr = &clnt->read_buffer[0];
        uint16_t header_start = 0, header_length = 0, header_version = 0;
        rtEncoder_DecodeUInt16(&itr, &header_start);
        rtEncoder_DecodeUInt16(&itr, &header_version);
        if((RTMSG_HEADER_MARKER != header_start) || (RTMSG_HEADER_VERSION != header_version))
        {
          rtLog_Warn("Bad header in message from %s - %s", clnt->ident, rtRouted_GetClientName(clnt));
          rtConnectedClient_Reset(clnt);
          break;
        }
        rtEncoder_DecodeUInt16(&itr, &header_length);
        if (header_length <= RTMESSAGEHEADER_PREAMBLE_LENGTH ||
            (size_t)header_length > clnt->read_buffer_capacity)
        {
          rtLog_Warn("Invalid header length %u from %s (buffer capacity %zu)",
                     header_length, clnt->ident, clnt->read_buffer_capacity);
          return RT_ERROR_INVALID_ARG;
        }
        clnt->bytes_to_read = (size_t)header_length;
        clnt->state = rtConnectionState_ReadHeader;
      }
    }
    break;

    case rtConnectionState_ReadHeader:
    {
      if (clnt->bytes_read == clnt->bytes_to_read)
      {
        if(RT_OK != rtMessageHeader_Decode(&clnt->header, clnt->read_buffer))
        {
          rtLog_Warn("Bad header in message from %s - %s", clnt->ident, rtRouted_GetClientName(clnt));
          rtConnectedClient_Reset(clnt);
          break;
        }
#ifdef ENABLE_ROUTER_BENCHMARKING
        if(clnt->header.flags & rtMessageFlags_Tainted)
          clock_gettime(CLOCK_MONOTONIC, &g_entry_exit_timestamps[g_timestamp_index][0]);
#endif
        size_t payload = (size_t)clnt->header.payload_length;
        if (payload > RTMSG_MAX_PAYLOAD_LENGTH)
        {
          rtLog_Info("Requested payload_length (%u) exceeds maximum supported size (%zu). Rejecting and disconnecting client.",
                     clnt->header.payload_length, (size_t)RTMSG_MAX_PAYLOAD_LENGTH);
          rtConnectedClient_Reset(clnt);
          return RT_ERROR;
        }
        if (clnt->bytes_to_read > (SIZE_MAX - payload))
        {
          rtLog_Info("Requested payload_length (%u) would overflow size_t. Rejecting and disconnecting client.", clnt->header.payload_length);
          rtConnectedClient_Reset(clnt);
          return RT_ERROR;
        }
        clnt->bytes_to_read += payload;
        clnt->state = rtConnectionState_ReadPayload;
        if (clnt->bytes_to_read > (SIZE_MAX - clnt->bytes_read))
        {
          rtLog_Info("Requested incoming data size would overflow size_t. Rejecting and disconnecting client.");
          rtConnectedClient_Reset(clnt);
          return RT_ERROR;
        }
        size_t incoming_data_size = clnt->bytes_to_read + clnt->bytes_read;
        if(clnt->read_buffer_capacity < incoming_data_size)
        {
          uint8_t * ptr = (uint8_t *)rt_try_realloc(clnt->read_buffer, incoming_data_size);
          if(NULL != ptr)
          {
            clnt->read_buffer = ptr;
            clnt->read_buffer_capacity = incoming_data_size;
            rtLog_Info("Reallocated read buffer to %zu bytes to accommodate traffic.", incoming_data_size);
          }
          else
          {
            rtLog_Info("Couldn't reallocate read buffer to accommodate %zu bytes. Rejecting and disconnecting client.", incoming_data_size);
            rtConnectedClient_Reset(clnt);
            return RT_ERROR;
          }
        }
      }
    }
    break;

    case rtConnectionState_ReadPayload:
    {
      if (clnt->bytes_read == clnt->bytes_to_read)
      {
        rtRouter_DispatchMessageFromClient(clnt);
#ifdef ENABLE_ROUTER_BENCHMARKING
        if(clnt->header.flags & rtMessageFlags_Tainted)
        {
          clock_gettime(CLOCK_MONOTONIC, &g_entry_exit_timestamps[g_timestamp_index][1]);
          if(g_timestamp_index < (MAX_TIMESTAMP_ENTRIES - 1))
            g_timestamp_index++;
        }
#endif
        rtConnectedClient_Reset(clnt);

        /* If the read buffer was expanded to deal with an unusually large message, shrink it to normal size to free that memory.*/
        if(RTMSG_CLIENT_READ_BUFFER_SIZE != clnt->read_buffer_capacity)
        {
          free(clnt->read_buffer);
          clnt->read_buffer = (uint8_t *)rt_malloc(RTMSG_CLIENT_READ_BUFFER_SIZE);
          if(NULL == clnt->read_buffer)
            rtLog_Fatal("Out of memory to create read buffer.");
          clnt->read_buffer_capacity = RTMSG_CLIENT_READ_BUFFER_SIZE;
        }
      }
    }
    break;
  }

  return RT_OK;
}

static rtError
rtRouted_PushFd(fd_set* fds, int fd, int* maxFd)
{
  if (fd < 0 || fd >= FD_SETSIZE)
  {
    rtLog_Error("Descriptor %d is outside select range [0, %d)", fd, FD_SETSIZE);
    return RT_ERROR_INVALID_ARG;
  }
  FD_SET(fd, fds);
  if (maxFd && fd > *maxFd)
    *maxFd = fd;
  return RT_OK;
}

static void
rtRouted_RegisterNewClient(int fd, struct sockaddr_storage* remote_endpoint)
{
  char remote_address[108];
  uint16_t remote_port;
  rtConnectedClient* new_client;

  remote_address[0] = '\0';
  remote_port = 0;
  new_client = (rtConnectedClient *)rt_malloc(sizeof(rtConnectedClient));
  new_client->fd = -1;
  new_client->inbox[0] = '\0';

  rtConnectedClient_Init(new_client, fd, remote_endpoint);
  rtSocketStorage_ToString(&new_client->endpoint, remote_address, sizeof(remote_address), &remote_port);
  snprintf(new_client->ident, RTMSG_ADDR_MAX, "%s:%d/%d", remote_address, remote_port, fd);
  rtVector_PushBack(gClients, new_client);

  rtLog_Debug("new client:%s", new_client->ident);
}

static void
rtRouted_AcceptClientConnection(rtListener* listener)
{
  int fd;
  socklen_t socket_length;
  struct sockaddr_storage remote_endpoint;

  socket_length = sizeof(struct sockaddr_storage);
  memset(&remote_endpoint, 0, sizeof(struct sockaddr_storage));

  fd = accept(listener->fd, (struct sockaddr *)&remote_endpoint, &socket_length);
  if (fd == -1)
  {
    rtLog_Warn("accept:%s", rtStrError(errno));
    return;
  }

  if (fd >= FD_SETSIZE)
  {
    rtLog_Warn("Rejecting client descriptor %d: select limit is %d", fd, FD_SETSIZE);
    close(fd);
    return;
  }

  if(remote_endpoint.ss_family != AF_UNIX)
  {
    uint32_t one = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0)
      rtLog_Warn("setsockopt failed: %s", strerror(errno));
  }
  rtRouted_RegisterNewClient(fd, &remote_endpoint);
}


void freeListener(void* p)
{
  free(p);
}
void freeClient(void* p)
{
  rtConnectedClient* client = (rtConnectedClient*)p;
  free(client->read_buffer);
  free(client->send_buffer);
  free(client);
}
void freeRoute(void* p)
{
  rtRouteEntry* route = (rtRouteEntry*)p;
  if(route->subscription)
    free(route->subscription);
  free(route);
}

static FILE* rtrouted_open_pid_file(const char* path)
{
  int fd;
  struct stat st;
  int flags = O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NONBLOCK;

#ifdef O_NOFOLLOW
  flags |= O_NOFOLLOW;
#endif

  fd = open(path, flags, 0600);
  if(fd < 0)
  {
    rtLog_Warn("failed to open pid file %s: %s", path, strerror(errno));
    return NULL;
  }

  if(fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
  {
    rtLog_Warn("refusing to use non-regular pid file %s", path);
    close(fd);
    return NULL;
  }

  if(fchmod(fd, 0600) != 0)
  {
    rtLog_Warn("failed to secure pid file permissions %s: %s", path, strerror(errno));
    close(fd);
    return NULL;
  }

  return fdopen(fd, "w");
}

int main(int argc, char* argv[])
{
  int c;
  int i;
  int run_in_foreground;
  int use_no_delay;
  int ret;
  char const* socket_name[RTMSG_MAX_LISTENING_SOCKETS];
  char const* config_file;
  char const* temp;
  int num_listeners = 0;
  rtRouteEntry* route;

  run_in_foreground = 0;
  use_no_delay = 1;
  config_file = "/etc/rtrouted.conf";

#ifdef INCLUDE_BREAKPAD
#ifdef RDKC_BUILD
  sleep(1);
  newBreakPadWrapExceptionHandler();
#else
  breakpad_ExceptionHandler();
#endif
#endif

  rtLog_SetLevel(RT_LOG_INFO);

  rtVector_Create(&gClients);
  rtVector_Create(&gListeners);
  rtVector_Create(&gRoutes);
  rtRoutingTree_Create(&gRoutingTree);
  rtList_Create(&g_discovery_result);

  FILE* pid_file = rtrouted_open_pid_file("/tmp/rtrouted.pid");
  if (!pid_file)
  {
    printf("failed to open pid file. %s\n", strerror(errno));
    return 0;
  }

  int fd = fileno(pid_file);
  int retval = flock(fd, LOCK_EX | LOCK_NB);
  if (retval != 0 && errno == EWOULDBLOCK)
  {
    rtLog_Warn("another instance of rtrouted is already running");
    exit(12);
  }
  ret = mkdir("/tmp/.rbus", 0755);
  if (ret != 0 && errno != EEXIST)
  {
    rtLog_Warn("failed to create directory /tmp/.rbus, errno=%d", errno);
  }
#ifdef ENABLE_RDKLOGGER
    rdk_logger_init("/etc/debug.ini");
#endif

  rtLog_SetOption(RT_USE_RDKLOGGER);
  rtLogSetLogHandler(NULL);

  // add internal route
  {
    route = (rtRouteEntry *)rt_malloc(sizeof(rtRouteEntry));
    route->subscription = NULL;
    rtString_Copy(route->expression, "_RTROUTED.>", RTMSG_MAX_EXPRESSION_LEN);
    route->message_handler = rtRouted_OnMessage;
    rtVector_PushBack(gRoutes, route);
    rtRoutingTree_AddTopicRoute(gRoutingTree, "_RTROUTED.INBOX.SUBSCRIBE", (void *)route, 0);
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTM_DISCOVER_WILDCARD_DESTINATIONS, (void *)route, 0);
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTM_DISCOVER_REGISTERED_COMPONENTS, (void *)route, 0);
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTM_DISCOVER_OBJECT_ELEMENTS, (void *)route, 0);
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTM_DISCOVER_ELEMENT_OBJECTS, (void *)route, 0);
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTROUTER_DIAG_DESTINATION, (void *)route, 0);
#ifdef WITH_SPAKE2
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTROUTED_KEY_EXCHANGE, (void *)route, 0);
#endif
#ifdef MSG_ROUNDTRIP_TIME
    rtRoutingTree_AddTopicRoute(gRoutingTree, RTROUTED_TRANSACTION_TIME_INFO, (void *)route, 0);
#endif
  }

  while (1)
  {
    int option_index = 0;
    static struct option long_options[] =
    {
      {"foreground",  no_argument,        0, 'f'},
      {"no-delay",    no_argument,        0, 'd' },
      {"log-level",   required_argument,  0, 'l' },
      {"debug-route", no_argument,        0, 'r' },
      {"socket",      required_argument,  0, 's' },
      { "config",     required_argument,  0, 'c' },
      { "help",       no_argument,        0, 'h' },
      {0, 0, 0, 0}
    };

    c = getopt_long(argc, argv, "c:dfl:rhs:", long_options, &option_index);
    if (c == -1)
      break;

    switch (c)
    {
      case 'c':
        config_file = optarg;
        break;
      case 's':
        socket_name[num_listeners++] = optarg;
        break;
      case 'd':
        use_no_delay = 0;
        break;
      case 'f':
        run_in_foreground = 1;
        break;
      case 'l':
        rtLog_SetLevel(rtLogLevelFromString(optarg));
        break;
      case 'h':
        rtRouted_PrintHelp();
        break;
      case 'r':
      {
        route = (rtRouteEntry *)rt_malloc(sizeof(rtRouteEntry));
        route->subscription = NULL;
        route->message_handler = &rtRouted_TrafficMonitorLog;
        rtString_Copy(route->expression, ">", RTMSG_MAX_EXPRESSION_LEN);
        rtVector_PushBack(gRoutes, route);
      }
      case '?':
        break;
      default:
        fprintf(stderr, "?? getopt returned character code 0%o ??\n", c);
    }
  }
  /* Array manipulation for making unix socket as the first element of the socket_name array */
  for (i = 0; (num_listeners > 0 && i < num_listeners); i++)
  {
    if(!strncmp(socket_name[i], "unix", 4))
    {
      temp = socket_name[i];
      socket_name[i] = socket_name[0];
      socket_name[0] = temp;
      break;
    }
  }

  if (!run_in_foreground)
  {
    ret = daemon(0 /*chdir to "/"*/, 1 /*redirect stdout/stderr to /dev/null*/ );
    if (ret == -1)
    {
      rtLog_Fatal("failed to fork off daemon. %s", rtStrError(errno));
      exit(1);
    }
  }
  else
  {
    rtLog_Debug("running in foreground");
  }

  if (config_file && rtRouted_FileExists(config_file))
  {
    if (RT_OK != rtRouted_ParseConfig(config_file))
    {
      rtLog_Fatal("Failed to parse config file: %s", config_file);
      exit(1);
    }
  }
  else
  {
    if(0 == num_listeners)
    {
      socket_name[0] = "unix:///tmp/rtrouted";
      num_listeners = 1;
    }

    int indefinite_retry = 0;
    for(i = 0; i < num_listeners; i++)
    {
      rtListener* listener = NULL;
      rtRouteBase_BindListener(socket_name[i], use_no_delay, indefinite_retry, &listener);
      rtVector_PushBack(gListeners, listener);
      indefinite_retry  = 1;
    }
  }

  if(access("/nvram/rtrouted_traffic_monitor", F_OK) == 0)
    g_enable_traffic_monitor = 1;

  while (is_running)
  {
    int n;
    int max_fd;
    fd_set read_fds;
    fd_set err_fds;
    struct timeval timeout;

    max_fd= -1;
    FD_ZERO(&read_fds);
    FD_ZERO(&err_fds);
    timeout.tv_sec = 10;
    timeout.tv_usec = 0;

    for (i = 0, n = rtVector_Size(gListeners); i < n; ++i)
    {
      rtListener* listener = (rtListener *) rtVector_At(gListeners, i);
      if (listener)
      {
        if (rtRouted_PushFd(&read_fds, listener->fd, &max_fd) != RT_OK ||
            rtRouted_PushFd(&err_fds, listener->fd, &max_fd) != RT_OK)
        {
          rtLog_Warn("Failed to add listener fd %d to select set; skipping", listener->fd);
        }
      }
    }

    for (i = 0, n = rtVector_Size(gClients); i < n; ++i)
    {
      rtConnectedClient* clnt = (rtConnectedClient *) rtVector_At(gClients, i);
      if (clnt)
      {
        if (rtRouted_PushFd(&read_fds, clnt->fd, &max_fd) != RT_OK ||
            rtRouted_PushFd(&err_fds, clnt->fd, &max_fd) != RT_OK)
        {
          rtLog_Warn("Failed to add client fd %d (%s) to select set; skipping", clnt->fd, clnt->ident);
        }
      }
    }

    ret = select(max_fd + 1, &read_fds, NULL, &err_fds, &timeout);
    if (ret == 0)
      continue;

    if (ret == -1)
    {
      rtLog_Warn("select:%s", rtStrError(errno));
      continue;
    }

    for (i = 0, n = rtVector_Size(gListeners); i < n; ++i)
    {
      rtListener* listener = (rtListener *) rtVector_At(gListeners, i);
      if (FD_ISSET(listener->fd, &read_fds))
        rtRouted_AcceptClientConnection(listener);
    }

    for (i = 0, n = rtVector_Size(gClients); i < n;)
    {
      rtConnectedClient* clnt = (rtConnectedClient *) rtVector_At(gClients, i);
      if (FD_ISSET(clnt->fd, &read_fds))
      {
        rtError err = rtConnectedClient_Read(clnt);
        if (err != RT_OK)
        {
          rtVector_RemoveItem(gClients, clnt, NULL);
          rtRouted_SendAdvisoryMessage(clnt, rtAdviseClientDisconnect);
          rtConnectedClient_Destroy(clnt);
          n--;
          continue;
        }
      }
      i++;
    }
  }

  rtVector_Destroy(gListeners, freeListener);
  rtVector_Destroy(gClients, freeClient);
  rtVector_Destroy(gRoutes, freeRoute);
  rtRoutingTree_Destroy(gRoutingTree);
  rtList_Destroy(g_discovery_result, NULL);
  fclose(pid_file);
#if WITH_SPAKE2
  if(g_spake2_L)
    free(g_spake2_L);
  if(g_spake2_w0)
    free(g_spake2_w0);
#endif

  return EXIT_SUCCESS;
}
