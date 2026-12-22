#include "gtest/gtest.h"
#include "rtSocket.h"
#include <cstring>
#include <cstdlib>
#include <string>
#include <cstdint>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

extern "C" {
#include "rtrouteBase.h"
}

class rtSocketHostLengthTest : public ::testing::TestWithParam<size_t>
{
};

TEST_P(rtSocketHostLengthTest, rejects_oversized_host_without_changing_endpoint)
{
  struct sockaddr_storage endpoint;
  std::memset(&endpoint, 0x5A, sizeof(endpoint));
  unsigned char original[sizeof(endpoint)];
  std::memcpy(original, &endpoint, sizeof(endpoint));
  const std::string address = "tcp://" + std::string(GetParam(), 'A') + ":12345";

  EXPECT_EQ(rtSocketStorage_FromString(&endpoint, address.c_str()), RT_ERROR_INVALID_ARG);
  EXPECT_EQ(std::memcmp(&endpoint, original, sizeof(endpoint)), 0);

  ASSERT_EQ(rtSocketStorage_FromString(&endpoint, "tcp://127.0.0.1:12345"), RT_OK);
  EXPECT_EQ(endpoint.ss_family, AF_INET);
}

INSTANTIATE_TEST_SUITE_P(Critical008, rtSocketHostLengthTest,
                        ::testing::Values(size_t(128), size_t(129), size_t(4096)));

TEST(rtSocketTest, parses_valid_ipv4_address)
{
  struct sockaddr_storage endpoint = {};
  ASSERT_EQ(rtSocketStorage_FromString(&endpoint, "tcp://127.0.0.1:12345"), RT_OK);
  ASSERT_EQ(endpoint.ss_family, AF_INET);

  const struct sockaddr_in* ipv4 = reinterpret_cast<const struct sockaddr_in*>(&endpoint);
  EXPECT_EQ(ntohs(ipv4->sin_port), 12345);
  EXPECT_EQ(ntohl(ipv4->sin_addr.s_addr), 0x7F000001u);
}

TEST(rtSocketTest, preserves_unix_address_parsing)
{
  struct sockaddr_storage endpoint = {};
  ASSERT_EQ(rtSocketStorage_FromString(&endpoint, "unix:///tmp/rbus-socket-test"), RT_OK);
  ASSERT_EQ(endpoint.ss_family, AF_UNIX);

  const struct sockaddr_un* unixEndpoint = reinterpret_cast<const struct sockaddr_un*>(&endpoint);
  EXPECT_STREQ(unixEndpoint->sun_path, "/tmp/rbus-socket-test");
}

TEST(rtSocketTest, rejects_disabled_direct_unix_listener)
{
  EXPECT_EQ(rtRouteDirect_StartInstance("unix:///tmp/rbus-disabled-direct-test", NULL),
            RT_ERROR_INVALID_OPERATION);
}

TEST(rtSocketTest, rejects_disabled_direct_tcp_listener)
{
  EXPECT_EQ(rtRouteDirect_StartInstance("tcp://127.0.0.1:0", NULL),
            RT_ERROR_INVALID_OPERATION);
}

TEST(rtSocketTest, unix_listener_creates_permissions_and_preserves_umask)
{
  char directory[] = "/tmp/rbus-listener-test-XXXXXX";
  ASSERT_NE(mkdtemp(directory), nullptr);
  const std::string path = std::string(directory) + "/socket";
  const std::string address = "unix://" + path;
  const mode_t masks[] = {0000, 0022, 0077, 0777};

  for(mode_t mask : masks)
  {
    rtListener* listener = NULL;
    mode_t original = umask(mask);
    rtError result = rtRouteBase_BindListener(address.c_str(), 0, 0, &listener);
    mode_t observed = umask(original);
    EXPECT_EQ(observed, mask);
    EXPECT_EQ(result, RT_OK);
    if(listener)
    {
      struct stat status = {};
      EXPECT_EQ(stat(path.c_str(), &status), 0);
      EXPECT_TRUE(S_ISSOCK(status.st_mode));
      EXPECT_EQ(status.st_mode & 0777, mode_t(0666));

      EXPECT_EQ(chmod(path.c_str(), 0400), 0);
      rtListener* duplicate = NULL;
      original = umask(mask);
      result = rtRouteBase_BindListener(address.c_str(), 0, 0, &duplicate);
      observed = umask(original);
      EXPECT_EQ(observed, mask);
      EXPECT_NE(result, RT_OK);
      EXPECT_EQ(stat(path.c_str(), &status), 0);
      EXPECT_EQ(status.st_mode & 0777, mode_t(0400));
      if(duplicate)
      {
        rtRouteBase_CloseListener(duplicate);
        free(duplicate);
      }
      rtRouteBase_CloseListener(listener);
      free(listener);
      EXPECT_EQ(unlink(path.c_str()), 0);
    }
  }
  EXPECT_EQ(rmdir(directory), 0);
}

class rtRouteDirectSendMessageTest : public ::testing::Test
{
protected:
  int fds[2];

  void SetUp() override
  {
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  }

  void TearDown() override
  {
    close(fds[0]);
    close(fds[1]);
  }

  /* exact-size heap object: an access behind clientTopic is an AddressSanitizer error */
  rtPrivateClientInfo* newClient(const std::string& topic, size_t copyLen, int id)
  {
    rtPrivateClientInfo* client = static_cast<rtPrivateClientInfo*>(std::calloc(1, sizeof(rtPrivateClientInfo)));
    client->clientFD = fds[0];
    client->clientID = id;
    std::memcpy(client->clientTopic, topic.data(), copyLen);
    return client;
  }

  std::string readAll()
  {
    char buff[4096];
    ssize_t n = recv(fds[1], buff, sizeof(buff), MSG_DONTWAIT);
    return n > 0 ? std::string(buff, n) : std::string();
  }

  static uint32_t be32(const std::string& s, size_t off)
  {
    return (uint32_t(uint8_t(s[off])) << 24) | (uint32_t(uint8_t(s[off + 1])) << 16) |
           (uint32_t(uint8_t(s[off + 2])) << 8) | uint32_t(uint8_t(s[off + 3]));
  }

  /* header layout: marker(2) version(2) header_length(2) sequence(4) flags(4) control_data(4) payload_length(4) topic ... */
  void expectMessage(const std::string& wire, const std::string& topic, uint32_t control, const std::string& payload)
  {
    ASSERT_GE(wire.size(), size_t(22));
    size_t headerLength = (size_t(uint8_t(wire[4])) << 8) | size_t(uint8_t(wire[5]));
    ASSERT_EQ(wire.size(), headerLength + payload.size());
    EXPECT_EQ(be32(wire, 14), control);
    EXPECT_EQ(be32(wire, 18), uint32_t(payload.size()));
    EXPECT_NE(wire.substr(0, headerLength).find(topic), std::string::npos);
    EXPECT_EQ(wire.substr(headerLength), payload);
  }
};

TEST_F(rtRouteDirectSendMessageTest, rejects_client_topic_without_terminating_nul)
{
  const std::string topic(256, 'A');
  rtPrivateClientInfo* client = newClient(topic, 256, 7);
  const uint8_t payload[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

  EXPECT_EQ(rtRouteDirect_SendMessage(client, payload, sizeof(payload), 99, false), RT_ERROR);
  EXPECT_EQ(readAll(), std::string());
  std::free(client);
}

TEST_F(rtRouteDirectSendMessageTest, sends_short_topic)
{
  const std::string topic = "Device.Topic";
  rtPrivateClientInfo* client = newClient(topic, topic.size(), 7);
  const std::string payload = "0123456789abcdef";

  EXPECT_EQ(rtRouteDirect_SendMessage(client, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 99, false), RT_OK);
  expectMessage(readAll(), topic, 7, payload);
  std::free(client);
}

TEST_F(rtRouteDirectSendMessageTest, sends_255_character_topic)
{
  const std::string topic(255, 'T');
  rtPrivateClientInfo* client = newClient(topic, topic.size(), 7);
  const std::string payload = "payload";

  EXPECT_EQ(rtRouteDirect_SendMessage(client, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 99, false), RT_OK);
  expectMessage(readAll(), topic, 7, payload);
  std::free(client);
}

TEST_F(rtRouteDirectSendMessageTest, sends_empty_topic)
{
  rtPrivateClientInfo* client = newClient("", 0, 7);
  const std::string payload = "x";

  EXPECT_EQ(rtRouteDirect_SendMessage(client, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 99, false), RT_OK);
  expectMessage(readAll(), "", 7, payload);
  std::free(client);
}

TEST_F(rtRouteDirectSendMessageTest, raw_data_uses_subscription_id)
{
  const std::string topic = "Device.Topic";
  rtPrivateClientInfo* client = newClient(topic, topic.size(), 7);
  const std::string payload = "raw";

  EXPECT_EQ(rtRouteDirect_SendMessage(client, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 99, true), RT_OK);
  expectMessage(readAll(), topic, 99, payload);
  std::free(client);
}
