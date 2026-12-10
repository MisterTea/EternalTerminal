#include "PipeSocketHandler.hpp"
#include "PortForwardHandler.hpp"
#include "TcpSocketHandler.hpp"
#include "TestHeaders.hpp"

#ifndef WIN32
#include <sys/resource.h>
#endif
#ifdef __linux__
#include <poll.h>

#include "TerminalSocket.hpp"
#endif

using namespace et;

namespace {
class FakePortForwardSocketHandler : public SocketHandler {
 public:
  struct ReadAction {
    int result;
    string data;
    int err;
  };

  string endpointKey(const SocketEndpoint& endpoint) const {
    string key = endpoint.has_name() ? endpoint.name() : "";
    key += "|";
    key += endpoint.has_port() ? std::to_string(endpoint.port()) : "";
    return key;
  }

  void queueRead(int fd, int result, const string& data = "", int err = 0) {
    readQueue[fd].push_back({result, data, err});
  }

  void queueAccept(int listenFd, int resultFd) {
    acceptQueue[listenFd].push_back(resultFd);
  }

  void setConnectResult(int fd) { connectResults = {fd}; }

  bool hasData(int fd) override {
    auto it = readQueue.find(fd);
    return it != readQueue.end() && !it->second.empty();
  }

  ssize_t read(int fd, void* buf, size_t count) override {
    auto it = readQueue.find(fd);
    if (it == readQueue.end() || it->second.empty()) {
      SetErrno(EAGAIN);
      return -1;
    }
    auto action = it->second.front();
    it->second.pop_front();
    SetErrno(action.err);
    if (action.result > 0) {
      auto copyLen = std::min<size_t>(action.result, count);
      memcpy(buf, action.data.data(), copyLen);
    }
    return action.result;
  }

  ssize_t write(int fd, const void* buf, size_t count) override {
    writes[fd].emplace_back((const char*)buf, count);
    return count;
  }

  int connect(const SocketEndpoint& endpoint) override {
    connectEndpoints.push_back(endpoint);
    if (connectResults.empty()) {
      return -1;
    }
    int fd = connectResults.front();
    connectResults.pop_front();
    return fd;
  }

  set<int> listen(const SocketEndpoint& endpoint) override {
    int fd = nextListenFd++;
    auto key = endpointKey(endpoint);
    listenerFds[key] = {fd};
    return listenerFds[key];
  }

  set<int> getEndpointFds(const SocketEndpoint& endpoint) override {
    auto key = endpointKey(endpoint);
    auto it = listenerFds.find(key);
    if (it == listenerFds.end()) {
      return {};
    }
    return it->second;
  }

  int accept(int fd) override {
    auto& queue = acceptQueue[fd];
    if (queue.empty()) {
      SetErrno(EAGAIN);
      return -1;
    }
    int result = queue.front();
    queue.pop_front();
    if (result >= 0) {
      activeSockets.insert(result);
    }
    return result;
  }

  void stopListening(const SocketEndpoint& endpoint) override {
    stoppedEndpoints.push_back(endpoint);
    listenerFds.erase(endpointKey(endpoint));
  }

  void close(int fd) override {
    closedFds.push_back(fd);
    activeSockets.erase(fd);
  }

  vector<int> getActiveSockets() override {
    return vector<int>(activeSockets.begin(), activeSockets.end());
  }

  std::unordered_map<int, std::deque<ReadAction>> readQueue;
  std::unordered_map<int, std::deque<int>> acceptQueue;
  std::unordered_map<int, vector<string>> writes;
  std::unordered_map<string, set<int>> listenerFds;
  std::set<int> activeSockets;
  vector<int> closedFds;
  vector<SocketEndpoint> stoppedEndpoints;
  vector<SocketEndpoint> connectEndpoints;
  int nextListenFd = 100;
  std::deque<int> connectResults;
};

class FakeConnection : public Connection {
 public:
  FakeConnection() : Connection(nullptr, "", "") {}
  ~FakeConnection() override { shutdown(); }

  void writePacket(const Packet& packet) override {
    sentPackets.push_back(packet);
  }

  vector<Packet> sentPackets;
};

}  // namespace

#ifdef __linux__
TEST_CASE("Terminal commands survive truncated control data",
          "[PortForwardHandler]") {
  int router[2];
  REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, router) == 0);
  // Kernel credentials are larger than the control buffer for one descriptor.
  int passCred = 1;
  REQUIRE(::setsockopt(router[1], SOL_SOCKET, SO_PASSCRED, &passCred,
                       sizeof(passCred)) == 0);
  char commands[] = {TERMINAL_SOCKET_CONNECT, TERMINAL_CLOSE};
  REQUIRE(::write(router[0], commands, sizeof(commands)) == sizeof(commands));
  TerminalSocketOpener opener;
  for (char expected : commands) {
    char actual;
    REQUIRE(opener.readCommand(router[1], &actual) == 1);
    CHECK(actual == expected);
  }
  ::close(router[0]);
  ::close(router[1]);
}

TEST_CASE("Terminal socket handoff waits for a writable router",
          "[PortForwardHandler]") {
  int router[2];
  REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, router) == 0);
  char data[4096]{};
  while (::send(router[0], data, sizeof(data), 0) > 0) {
  }
  REQUIRE(errno == EAGAIN);

  auto pipe = make_shared<PipeSocketHandler>();
  PortForwardHandler forwards(make_shared<FakePortForwardSocketHandler>(),
                              pipe);
  FakeConnection client;
  TerminalUserInfo user;
  user.set_fd(router[0]);
  user.set_supports_socket_connect(true);
  TerminalSocketRequests requests(user, *pipe, forwards, client);
  PortForwardDestinationRequest request;
  request.set_fd(42);
  request.mutable_destination()->set_name("/dev/null/not-a-socket");
  REQUIRE(requests.tryHandle(request));

  set<int> read, write, refresh;
  requests.addFds(read, write, refresh);
  REQUIRE(write == set<int>{router[0]});
  requests.update(read, write);  // The router filled after poll.
  REQUIRE(client.sentPackets.empty());
  while (::recv(router[1], data, sizeof(data), 0) > 0) {
  }
  REQUIRE(errno == EAGAIN);
  requests.update(read, write);

  TerminalSocketOpener opener;
  char command;
  REQUIRE(opener.readCommand(router[1], &command) == 1);
  REQUIRE(command == TERMINAL_SOCKET_CONNECT);
  requests.addFds(read, write, refresh);
  REQUIRE(read.size() == 1);
  pollfd reply{*read.begin(), POLLIN, 0};
  REQUIRE(::poll(&reply, 1, 3000) == 1);
  requests.update(read, {});
  REQUIRE(client.sentPackets.size() == 1);
  auto response = stringToProto<PortForwardDestinationResponse>(
      client.sentPackets.front().getPayload());
  CHECK(response.clientfd() == 42);
  CHECK(response.error() == strerror(ENOTDIR));
  ::close(router[0]);
  ::close(router[1]);
}
#endif

TEST_CASE("PortForwardHandler constructor", "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();

  PortForwardHandler handler(networkHandler, pipeHandler);

  // Handler should be constructed without errors
  REQUIRE(true);
}

TEST_CASE("PortForwardHandler update with no handlers",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  handler.update(&requests, &dataToSend);

  CHECK(requests.empty());
  CHECK(dataToSend.empty());
}

TEST_CASE("PortForwardHandler createSource with port forward",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  PortForwardSourceRequest request;
  SocketEndpoint source;
  source.set_port(8080);
  *request.mutable_source() = source;

  SocketEndpoint destination;
  destination.set_port(9090);
  *request.mutable_destination() = destination;

  PortForwardSourceResponse response =
      handler.createSource(request, nullptr, 1000, 1000);

  CHECK_FALSE(response.has_error());
}

#ifndef WIN32
TEST_CASE("PortForwardHandler rejects a tunnel with no source or name",
          "[PortForwardHandler]") {
  // A client-supplied reverse tunnel with neither a source nor an
  // environment variable must be refused, not abort the daemon.
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<PipeSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  PortForwardSourceRequest request;
  request.mutable_destination()->set_name("/unused/destination");
  auto response = handler.createSource(request, nullptr, getuid(), getgid());
  CHECK(response.has_error());
}

TEST_CASE("PortForwardHandler removes its generated socket directory",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<PipeSocketHandler>();
  string sourceName;
  {
    PortForwardHandler handler(networkHandler, pipeHandler);
    PortForwardSourceRequest request;
    request.mutable_destination()->set_name("/unused/destination");
    auto response =
        handler.createSource(request, &sourceName, getuid(), getgid());
    REQUIRE_FALSE(response.has_error());
    REQUIRE_FALSE(sourceName.empty());
    CHECK(fs::exists(sourceName));
  }
  CHECK_FALSE(fs::exists(sourceName));
  CHECK_FALSE(fs::exists(fs::path(sourceName).parent_path()));
}

TEST_CASE("PortForwardHandler preserves user-specified socket directories",
          "[PortForwardHandler]") {
  string pattern = GetTempDirectory() + "et_forward_test_XXXXXX";
  char* directory = mkdtemp(&pattern[0]);
  REQUIRE(directory != nullptr);
  const string sourceName = string(directory) + "/sock";
  {
    auto networkHandler = make_shared<FakePortForwardSocketHandler>();
    auto pipeHandler = make_shared<PipeSocketHandler>();
    PortForwardHandler handler(networkHandler, pipeHandler);
    PortForwardSourceRequest request;
    request.mutable_source()->set_name(sourceName);
    request.mutable_destination()->set_name("/unused/destination");
    auto response = handler.createSource(request, nullptr, getuid(), getgid());
    REQUIRE_FALSE(response.has_error());
  }
  CHECK(fs::exists(directory));
  fs::remove(sourceName);
  fs::remove(directory);
}

TEST_CASE("PortForwardHandler directory removal does not follow symlinks",
          "[PortForwardHandler]") {
  string pattern = GetTempDirectory() + "et_forward_test_XXXXXX";
  char* directory = mkdtemp(&pattern[0]);
  REQUIRE(directory != nullptr);
  const fs::path root(directory);
  const auto target = root / "target";
  const auto moved = root / "moved";
  fs::create_directory(target);
  {
    std::ofstream marker((target / "sock").string());
    marker << "preserve this file";
  }
  string sourceName;
  {
    auto networkHandler = make_shared<FakePortForwardSocketHandler>();
    auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
    PortForwardHandler handler(networkHandler, pipeHandler);
    PortForwardSourceRequest request;
    request.mutable_destination()->set_name("/unused/destination");
    auto response =
        handler.createSource(request, &sourceName, getuid(), getgid());
    REQUIRE_FALSE(response.has_error());
    auto sourceDirectory = fs::path(sourceName).parent_path();
    fs::rename(sourceDirectory, moved);
    fs::create_directory_symlink(target, sourceDirectory);
  }
  CHECK(fs::exists(target / "sock"));
  CHECK_FALSE(fs::exists(fs::path(sourceName).parent_path()));
  fs::remove(moved / "sock");
  fs::remove(moved);
  fs::remove(target / "sock");
  fs::remove(target);
  fs::remove(root);
}
#endif

// SKIPPED: Test creates actual Unix sockets and chmod fails in some
// environments (WSL) Error: chmod fails with EINVAL (22) on Unix domain sockets
// in WSL2
//
// TEST_CASE("PortForwardHandler createSource with named pipe",
//           "[PortForwardHandler]") {
//   auto networkHandler = make_shared<FakePortForwardSocketHandler>();
//   auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
//   PortForwardHandler handler(networkHandler, pipeHandler);
//
//   PortForwardSourceRequest request;
//   SocketEndpoint destination;
//   destination.set_name("/tmp/test.sock");
//   *request.mutable_destination() = destination;
//
//   string sourceName;
//   PortForwardSourceResponse response =
//       handler.createSource(request, &sourceName, 1000, 1000);
//
//   CHECK_FALSE(response.has_error());
//   CHECK_FALSE(sourceName.empty());
// }

TEST_CASE("PortForwardHandler createSource error when source and sourceName",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  PortForwardSourceRequest request;
  SocketEndpoint source;
  source.set_name("/tmp/source.sock");
  *request.mutable_source() = source;

  SocketEndpoint destination;
  destination.set_name("/tmp/dest.sock");
  *request.mutable_destination() = destination;

  string sourceName;
  PortForwardSourceResponse response =
      handler.createSource(request, &sourceName, 1000, 1000);

  CHECK(response.has_error());
}

TEST_CASE("PortForwardHandler createDestination with port (IPv6)",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  networkHandler->setConnectResult(42);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_port(8080);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 100);
  CHECK_FALSE(response.has_error());
  CHECK(response.has_socketid());
  REQUIRE(networkHandler->connectEndpoints.size() == 1);
  CHECK(networkHandler->connectEndpoints[0].name() == "::1");
  CHECK(networkHandler->connectEndpoints[0].port() == 8080);
}

TEST_CASE("PortForwardHandler empty TCP host uses loopback",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  networkHandler->setConnectResult(42);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_name("");
  destination.set_port(8080);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 100);
  CHECK_FALSE(response.has_error());
  CHECK(response.has_socketid());
  REQUIRE(networkHandler->connectEndpoints.size() == 1);
  CHECK(networkHandler->connectEndpoints[0].name() == "::1");
  CHECK(networkHandler->connectEndpoints[0].port() == 8080);
}

TEST_CASE("PortForwardHandler createDestination with port fallback to IPv4",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  bool ipv4Available = false;
  SECTION("IPv4 succeeds") {
    networkHandler->connectResults = {-1, 42};
    ipv4Available = true;
  }
  SECTION("Both addresses fail") { networkHandler->connectResults = {-1, -1}; }

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_port(8080);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 100);
  CHECK(response.has_error() == !ipv4Available);
  CHECK(response.has_socketid() == ipv4Available);
  REQUIRE(networkHandler->connectEndpoints.size() == 2);
  CHECK(networkHandler->connectEndpoints[0].name() == "::1");
  CHECK(networkHandler->connectEndpoints[1].name() == "127.0.0.1");
}

TEST_CASE("PortForwardHandler createDestination uses explicit TCP host",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  networkHandler->setConnectResult(42);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_name("destination.example.com");
  destination.set_port(22);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 100);
  CHECK_FALSE(response.has_error());
  CHECK(response.has_socketid());
  REQUIRE(networkHandler->connectEndpoints.size() == 1);
  CHECK(networkHandler->connectEndpoints[0].name() ==
        "destination.example.com");
  CHECK(networkHandler->connectEndpoints[0].port() == 22);
}

TEST_CASE("PortForwardHandler does not replace a failed explicit TCP host",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_name("destination.example.com");
  destination.set_port(22);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.has_error());
  CHECK_FALSE(response.has_socketid());
  REQUIRE(networkHandler->connectEndpoints.size() == 1);
  CHECK(networkHandler->connectEndpoints[0].name() ==
        "destination.example.com");
  CHECK(networkHandler->connectEndpoints[0].port() == 22);
}

TEST_CASE("PortForwardHandler createDestination with pipe",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  pipeHandler->setConnectResult(55);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_name("/tmp/test.sock");
  *request.mutable_destination() = destination;
  request.set_fd(200);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 200);
  CHECK_FALSE(response.has_error());
  CHECK(response.has_socketid());
  REQUIRE(pipeHandler->connectEndpoints.size() == 1);
  CHECK(pipeHandler->connectEndpoints[0].name() == "/tmp/test.sock");
}

TEST_CASE("PortForwardHandler createDestination connection failed",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  networkHandler->setConnectResult(-1);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_port(8080);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  PortForwardDestinationResponse response = handler.createDestination(request);

  CHECK(response.clientfd() == 100);
  CHECK(response.has_error());
  CHECK_FALSE(response.has_socketid());
}

#ifndef WIN32
TEST_CASE("PortForwardHandler createDestination survives descriptor exhaustion",
          "[PortForwardHandler]") {
  // Reconnect can replay a backlog of forwarded ssh-agent requests at once.
  // Running out of descriptors must fail that destination, not abort.
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<PipeSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  string pattern = GetTempDirectory() + "et_forward_emfile_XXXXXX";
  string directory = string(mkdtemp(&pattern[0]));
  SocketEndpoint endpoint;
  endpoint.set_name(directory + "/agent.sock");
  set<int> listenFds = pipeHandler->listen(endpoint);
  REQUIRE(!listenFds.empty());

  PortForwardDestinationRequest request;
  *request.mutable_destination() = endpoint;
  request.set_fd(300);

  struct rlimit original;
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &original) == 0);
  // Every descriptor below the lowest free one is in use, so capping the
  // soft limit there makes the next socket() fail with EMFILE.
  int lowestFree = ::dup(*listenFds.begin());
  REQUIRE(lowestFree >= 0);
  ::close(lowestFree);
  struct rlimit capped = original;
  capped.rlim_cur = lowestFree;

  PortForwardDestinationResponse response;
  {
    struct RestoreLimit {
      const struct rlimit& limit;
      ~RestoreLimit() { ::setrlimit(RLIMIT_NOFILE, &limit); }
    } restore{original};
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &capped) == 0);
    response = handler.createDestination(request);
  }

  CHECK(response.clientfd() == 300);
  CHECK(response.has_error());
  CHECK(response.error() == strerror(EMFILE));
  CHECK_FALSE(response.has_socketid());

  // Once descriptors are available again, the same destination connects.
  PortForwardDestinationResponse retry = handler.createDestination(request);
  CHECK_FALSE(retry.has_error());
  CHECK(retry.has_socketid());

  pipeHandler->stopListening(endpoint);
  fs::remove_all(directory);
}
#endif

TEST_CASE("PortForwardHandler handlePacket PORT_FORWARD_DATA destination",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  // First create a destination
  networkHandler->setConnectResult(42);
  PortForwardDestinationRequest destRequest;
  SocketEndpoint destination;
  destination.set_port(8080);
  *destRequest.mutable_destination() = destination;
  destRequest.set_fd(100);
  PortForwardDestinationResponse destResponse =
      handler.createDestination(destRequest);
  REQUIRE_FALSE(destResponse.has_error());
  int socketId = destResponse.socketid();

  // Send data to the destination
  PortForwardData data;
  data.set_sourcetodestination(true);
  data.set_socketid(socketId);
  data.set_buffer("test data");

  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DATA),
                protoToString(data));
  handler.handlePacket(packet, connection);

  // Check that data was written to the socket
  REQUIRE(networkHandler->writes.count(42) == 1);
  CHECK(networkHandler->writes[42][0] == "test data");
}

TEST_CASE("PortForwardHandler closes destinations on remote close or error",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  networkHandler->setConnectResult(42);
  PortForwardDestinationRequest destRequest;
  destRequest.mutable_destination()->set_port(8080);
  destRequest.set_fd(100);
  PortForwardDestinationResponse destResponse =
      handler.createDestination(destRequest);
  REQUIRE_FALSE(destResponse.has_error());
  PortForwardData data;
  data.set_sourcetodestination(true);
  data.set_socketid(destResponse.socketid());
  SECTION("Close") { data.set_closed(true); }
  SECTION("Error") { data.set_error("connection error"); }

  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DATA),
                protoToString(data));
  handler.handlePacket(packet, connection);

  CHECK(networkHandler->closedFds == vector<int>{42});
}

TEST_CASE("PortForwardHandler handlePacket PORT_FORWARD_DESTINATION_REQUEST",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  networkHandler->setConnectResult(42);

  PortForwardDestinationRequest request;
  SocketEndpoint destination;
  destination.set_port(8080);
  *request.mutable_destination() = destination;
  request.set_fd(100);

  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_REQUEST),
                protoToString(request));
  handler.handlePacket(packet, connection);

  // Check that a response was sent
  REQUIRE(connection->sentPackets.size() == 1);
  CHECK(connection->sentPackets[0].getHeader() ==
        uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE));
}

TEST_CASE("PortForwardHandler handlePacket PORT_FORWARD_DESTINATION_RESPONSE",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  // Create a source first
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Simulate accepting a connection on the source
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  // Get the listen fd
  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  // Queue an accept
  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  int clientFd = requests[0].fd();

  // Now handle the response
  PortForwardDestinationResponse response;
  response.set_clientfd(clientFd);
  response.set_socketid(456);

  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE),
                protoToString(response));
  handler.handlePacket(packet, connection);

  // The socket should be mapped now, verify by sending data
  handler.sendDataToSourceOnSocket(456, "test");
  REQUIRE(networkHandler->writes.count(123) == 1);
  CHECK(networkHandler->writes[123][0] == "test");
}

TEST_CASE(
    "PortForwardHandler handlePacket PORT_FORWARD_DESTINATION_RESPONSE with "
    "error",
    "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  // Create a source first
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Simulate accepting a connection on the source
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  int clientFd = requests[0].fd();

  // Response with error
  PortForwardDestinationResponse response;
  response.set_clientfd(clientFd);
  response.set_error("connection failed");

  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE),
                protoToString(response));
  handler.handlePacket(packet, connection);

  // The client fd should be closed
  CHECK(std::find(networkHandler->closedFds.begin(),
                  networkHandler->closedFds.end(),
                  123) != networkHandler->closedFds.end());
}

TEST_CASE("PortForwardHandler closeSourceFd", "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  // Create a source
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Accept a connection
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);

  // Close the source fd
  handler.closeSourceFd(123);

  // Verify it was closed
  CHECK(std::find(networkHandler->closedFds.begin(),
                  networkHandler->closedFds.end(),
                  123) != networkHandler->closedFds.end());
}

TEST_CASE("PortForwardHandler addSourceSocketId", "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  // Create a source
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Accept a connection
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);

  // Add socket ID mapping
  handler.addSourceSocketId(456, 123);

  // Verify we can send data to it
  handler.sendDataToSourceOnSocket(456, "test");
  REQUIRE(networkHandler->writes.count(123) == 1);
  CHECK(networkHandler->writes[123][0] == "test");
}

TEST_CASE("PortForwardHandler closeSourceSocketId", "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  // Create a source
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Accept and map a connection
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  handler.addSourceSocketId(456, 123);

  // Close by socket ID
  handler.closeSourceSocketId(456);

  // Verify it was closed
  CHECK(std::find(networkHandler->closedFds.begin(),
                  networkHandler->closedFds.end(),
                  123) != networkHandler->closedFds.end());
}

TEST_CASE("PortForwardHandler getForwardFds with no handlers",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  set<int> fds;
  handler.getForwardFds(&fds);

  CHECK(fds.empty());
}

TEST_CASE(
    "PortForwardHandler getForwardFds includes source and destination fds",
    "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  // Create a source (this creates a listener fd via listen())
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Create a destination
  networkHandler->setConnectResult(42);
  PortForwardDestinationRequest destRequest;
  SocketEndpoint dest2;
  dest2.set_port(3000);
  *destRequest.mutable_destination() = dest2;
  destRequest.set_fd(200);
  PortForwardDestinationResponse destResponse =
      handler.createDestination(destRequest);
  REQUIRE_FALSE(destResponse.has_error());

  set<int> fds;
  uint64_t generation;
  handler.getForwardFds(&fds, &generation);

  // Should include the source listener fd (assigned by
  // FakePortForwardSocketHandler)
  auto sourceFds = networkHandler->getEndpointFds(source);
  for (int fd : sourceFds) {
    CHECK(fds.count(fd) == 1);
  }

  // Should include the destination fd (42)
  CHECK(fds.count(42) == 1);
  CHECK(generation == handler.getForwardFdsGeneration());
}

TEST_CASE("PortForwardHandler getForwardFds excludes closed destination fds",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  auto connection = make_shared<FakeConnection>();

  // Create a destination
  networkHandler->setConnectResult(42);
  PortForwardDestinationRequest destRequest;
  SocketEndpoint dest;
  dest.set_port(3000);
  *destRequest.mutable_destination() = dest;
  destRequest.set_fd(200);
  PortForwardDestinationResponse destResponse =
      handler.createDestination(destRequest);
  REQUIRE_FALSE(destResponse.has_error());
  int socketId = destResponse.socketid();

  // Close the destination via a close packet
  PortForwardData data;
  data.set_sourcetodestination(true);
  data.set_socketid(socketId);
  data.set_closed(true);
  Packet packet(uint8_t(TerminalPacketType::PORT_FORWARD_DATA),
                protoToString(data));
  handler.handlePacket(packet, connection);

  set<int> fds;
  handler.getForwardFds(&fds);

  // Destination fd should be -1 after close, so not included
  CHECK(fds.count(42) == 0);
}

TEST_CASE("PortForwardHandler sendDataToSourceOnSocket",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  // Create a source
  PortForwardSourceRequest sourceRequest;
  SocketEndpoint source;
  source.set_port(8080);
  *sourceRequest.mutable_source() = source;
  SocketEndpoint destination;
  destination.set_port(9090);
  *sourceRequest.mutable_destination() = destination;
  handler.createSource(sourceRequest, nullptr, 1000, 1000);

  // Accept and map a connection
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;

  auto fds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(fds.empty());
  int listenFd = *(fds.begin());

  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  handler.addSourceSocketId(456, 123);

  // Send data
  handler.sendDataToSourceOnSocket(456, "hello world");

  // Verify data was written
  REQUIRE(networkHandler->writes.count(123) == 1);
  CHECK(networkHandler->writes[123][0] == "hello world");
}

TEST_CASE("PortForwardHandler removeSource stops listening",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  PortForwardSourceRequest request;
  request.mutable_source()->set_name("127.0.0.1");
  request.mutable_source()->set_port(18081);
  request.mutable_destination()->set_name("127.0.0.1");
  request.mutable_destination()->set_port(80);

  REQUIRE_FALSE(handler.createSource(request, nullptr, -1, -1).has_error());
  REQUIRE_FALSE(networkHandler->getEndpointFds(request.source()).empty());

  REQUIRE(handler.removeSource(request));
  REQUIRE_FALSE(networkHandler->stoppedEndpoints.empty());
  REQUIRE(networkHandler->getEndpointFds(request.source()).empty());
  REQUIRE_FALSE(handler.removeSource(request));
}

TEST_CASE("PortForwardHandler createSource and update are serialized",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  atomic<bool> start{false};
  atomic<int> errors{0};
  thread updater([&]() {
    while (!start.load()) {
    }
    for (int i = 0; i < 200; ++i) {
      vector<PortForwardDestinationRequest> requests;
      vector<PortForwardData> data;
      try {
        handler.update(&requests, &data);
      } catch (...) {
        errors++;
      }
    }
  });
  thread creator([&]() {
    while (!start.load()) {
    }
    for (int i = 0; i < 50; ++i) {
      PortForwardSourceRequest request;
      request.mutable_source()->set_port(20000 + i);
      request.mutable_destination()->set_port(80);
      try {
        auto resp = handler.createSource(request, nullptr, -1, -1);
        if (!resp.has_error()) {
          handler.removeSource(request);
        }
      } catch (...) {
        errors++;
      }
    }
  });
  start = true;
  updater.join();
  creator.join();
  REQUIRE(errors.load() == 0);
}

namespace {
string socks5AuthNoAuth() { return string("\x05\x01\x00", 3); }

string socks5ConnectIpv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d,
                         uint16_t port) {
  string req("\x05\x01\x00\x01", 4);
  req.push_back(static_cast<char>(a));
  req.push_back(static_cast<char>(b));
  req.push_back(static_cast<char>(c));
  req.push_back(static_cast<char>(d));
  req.push_back(static_cast<char>((port >> 8) & 0xff));
  req.push_back(static_cast<char>(port & 0xff));
  return req;
}

string socks5ConnectDomain(const string& host, uint16_t port) {
  string req("\x05\x01\x00\x03", 4);
  req.push_back(static_cast<char>(host.size()));
  req += host;
  req.push_back(static_cast<char>((port >> 8) & 0xff));
  req.push_back(static_cast<char>(port & 0xff));
  return req;
}
}  // namespace

TEST_CASE("PortForwardHandler SOCKS -D chooses destination after connect",
          "[PortForwardHandler][runtime-forward]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  SocketEndpoint source;
  source.set_name("127.0.0.1");
  source.set_port(1080);
  REQUIRE_FALSE(handler.createSocksSource(source).has_error());

  auto listenFds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(listenFds.empty());
  int listenFd = *listenFds.begin();
  networkHandler->queueAccept(listenFd, 200);
  networkHandler->queueRead(200, static_cast<int>(socks5AuthNoAuth().size()),
                            socks5AuthNoAuth());
  string connect = socks5ConnectIpv4(10, 0, 0, 2, 443) + "PING";
  networkHandler->queueRead(200, static_cast<int>(connect.size()), connect);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  CHECK(requests[0].fd() > 0);
  CHECK(requests[0].destination().name() == "10.0.0.2");
  CHECK(requests[0].destination().port() == 443);
  REQUIRE(networkHandler->writes.count(200) == 1);
  CHECK(networkHandler->writes[200][0] == string("\x05\x00", 2));

  PortForwardDestinationResponse ok;
  ok.set_clientfd(requests[0].fd());
  ok.set_socketid(7);
  handler.handlePacket(
      Packet(uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE),
             protoToString(ok)),
      nullptr);
  REQUIRE(networkHandler->writes[200].size() == 2);
  CHECK(networkHandler->writes[200][1].size() == 10);
  CHECK(static_cast<uint8_t>(networkHandler->writes[200][1][1]) == 0x00);

  dataToSend.clear();
  handler.update(&requests, &dataToSend);
  REQUIRE_FALSE(dataToSend.empty());
  CHECK(dataToSend.back().buffer() == "PING");
  CHECK(dataToSend.back().socketid() == 7);
}

TEST_CASE(
    "PortForwardHandler SOCKS preserves follow-on payload across separate "
    "reads",
    "[PortForwardHandler][runtime-forward]") {
  // Accept+auth first so the fd sits in socksPending. The next update()
  // advances handshakes (CONNECT completes) and then
  // listen()/takeCompletedSocks advances again; a follow-on read queued after
  // CONNECT must still be forwarded after PORT_FORWARD_DESTINATION_RESPONSE.
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  SocketEndpoint source;
  source.set_name("127.0.0.1");
  source.set_port(1080);
  REQUIRE_FALSE(handler.createSocksSource(source).has_error());

  auto listenFds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(listenFds.empty());
  int listenFd = *listenFds.begin();
  networkHandler->queueAccept(listenFd, 210);
  networkHandler->queueRead(210, static_cast<int>(socks5AuthNoAuth().size()),
                            socks5AuthNoAuth());

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend);
  REQUIRE(requests.empty());

  string connect = socks5ConnectIpv4(10, 0, 0, 3, 8443);
  networkHandler->queueRead(210, static_cast<int>(connect.size()), connect);
  networkHandler->queueRead(210, 5, "LATER");
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  CHECK(requests[0].fd() > 0);
  CHECK(requests[0].destination().name() == "10.0.0.3");
  CHECK(requests[0].destination().port() == 8443);

  PortForwardDestinationResponse ok;
  ok.set_clientfd(requests[0].fd());
  ok.set_socketid(9);
  handler.handlePacket(
      Packet(uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE),
             protoToString(ok)),
      nullptr);

  dataToSend.clear();
  handler.update(&requests, &dataToSend);
  REQUIRE_FALSE(dataToSend.empty());
  CHECK(dataToSend.back().buffer() == "LATER");
  CHECK(dataToSend.back().socketid() == 9);
}

TEST_CASE("PortForwardHandler SOCKS concurrent channels",
          "[PortForwardHandler][runtime-forward]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  SocketEndpoint source;
  source.set_port(1080);
  REQUIRE_FALSE(handler.createSocksSource(source).has_error());

  auto listenFds = networkHandler->getEndpointFds(source);
  REQUIRE_FALSE(listenFds.empty());
  int listenFd = *listenFds.begin();

  networkHandler->queueAccept(listenFd, 201);
  networkHandler->queueAccept(listenFd, 202);
  auto req1 = socks5AuthNoAuth() + socks5ConnectIpv4(1, 2, 3, 4, 80);
  auto req2 = socks5AuthNoAuth() + socks5ConnectDomain("db.internal", 5432);
  networkHandler->queueRead(201, static_cast<int>(req1.size()), req1);
  networkHandler->queueRead(202, static_cast<int>(req2.size()), req2);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend);
  // First accept completes one SOCKS handshake; second accept needs another
  // update because listen() returns one ready fd at a time.
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 2);
  CHECK(requests[0].destination().name() == "1.2.3.4");
  CHECK(requests[0].destination().port() == 80);
  CHECK(requests[1].destination().name() == "db.internal");
  CHECK(requests[1].destination().port() == 5432);

  handler.addSourceSocketId(11, 201);
  handler.addSourceSocketId(22, 202);
  networkHandler->queueRead(201, 4, "one!");
  networkHandler->queueRead(202, 4, "two!");

  dataToSend.clear();
  handler.update(&requests, &dataToSend);
  REQUIRE(dataToSend.size() >= 2);
  bool sawOne = false;
  bool sawTwo = false;
  for (const auto& pwd : dataToSend) {
    if (pwd.socketid() == 11 && pwd.buffer() == "one!") {
      sawOne = true;
    }
    if (pwd.socketid() == 22 && pwd.buffer() == "two!") {
      sawTwo = true;
    }
  }
  CHECK(sawOne);
  CHECK(sawTwo);

  handler.sendDataToSourceOnSocket(11, "A");
  handler.sendDataToSourceOnSocket(22, "B");
  CHECK(networkHandler->writes[201].back() == "A");
  CHECK(networkHandler->writes[202].back() == "B");
}

TEST_CASE("PortForwardHandler SOCKS unix destination via domain",
          "[PortForwardHandler][runtime-forward]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  SocketEndpoint source;
  source.set_port(1080);
  REQUIRE_FALSE(handler.createSocksSource(source).has_error());

  auto listenFds = networkHandler->getEndpointFds(source);
  int listenFd = *listenFds.begin();
  networkHandler->queueAccept(listenFd, 301);
  auto req =
      socks5AuthNoAuth() + socks5ConnectDomain("/var/run/docker.sock", 0);
  networkHandler->queueRead(301, static_cast<int>(req.size()), req);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  CHECK(requests[0].destination().name() == "/var/run/docker.sock");
  CHECK_FALSE(requests[0].destination().has_port());
}

#ifndef WIN32
TEST_CASE("PortForwardHandler -W stdio byte forward without shell",
          "[PortForwardHandler][runtime-forward]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  int inPipe[2];
  int outPipe[2];
  REQUIRE(pipe(inPipe) == 0);
  REQUIRE(pipe(outPipe) == 0);
  REQUIRE(fcntl(inPipe[0], F_SETFL, O_NONBLOCK) == 0);
  REQUIRE(fcntl(outPipe[1], F_SETFL, O_NONBLOCK) == 0);

  SocketEndpoint destination;
  destination.set_name("127.0.0.1");
  destination.set_port(9);
  REQUIRE_FALSE(
      handler.createStdioForward(destination, inPipe[0], outPipe[1], false)
          .has_error());
  CHECK(handler.hasActiveStdioForward());

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend);

  REQUIRE(requests.size() == 1);
  CHECK(requests[0].fd() > 0);
  CHECK(requests[0].destination().name() == "127.0.0.1");
  CHECK(requests[0].destination().port() == 9);

  handler.addSourceSocketId(77, inPipe[0]);
  const char payload[] = "stdio-bytes";
  REQUIRE(write(inPipe[1], payload, sizeof(payload) - 1) ==
          static_cast<ssize_t>(sizeof(payload) - 1));

  requests.clear();
  dataToSend.clear();
  handler.update(&requests, &dataToSend);
  REQUIRE(dataToSend.size() == 1);
  CHECK(dataToSend[0].socketid() == 77);
  CHECK(dataToSend[0].buffer() == "stdio-bytes");
  CHECK(dataToSend[0].sourcetodestination());

  handler.sendDataToSourceOnSocket(77, "from-remote");
  char buf[64];
  ssize_t n = read(outPipe[0], buf, sizeof(buf));
  REQUIRE(n == static_cast<ssize_t>(strlen("from-remote")));
  CHECK(string(buf, n) == "from-remote");

  // Stdin EOF half-closes the request direction and keeps stdout open.
  close(inPipe[1]);
  requests.clear();
  dataToSend.clear();
  handler.update(&requests, &dataToSend);
  REQUIRE_FALSE(dataToSend.empty());
  CHECK(dataToSend.back().closed());
  CHECK(dataToSend.back().half_close());
  CHECK(handler.hasActiveStdioForward());

  handler.sendDataToSourceOnSocket(77, "after-eof");
  n = read(outPipe[0], buf, sizeof(buf));
  REQUIRE(n == static_cast<ssize_t>(strlen("after-eof")));
  CHECK(string(buf, n) == "after-eof");

  handler.closeSourceSocketId(77);
  CHECK_FALSE(handler.hasActiveStdioForward());

  close(inPipe[0]);
  close(outPipe[0]);
  close(outPipe[1]);
}
#endif

TEST_CASE("Late forwarding responses cannot attach a recycled descriptor",
          "[PortForwardHandler]") {
  class InspectableForwardHandler : public PortForwardHandler {
   public:
    using PortForwardHandler::PortForwardHandler;
    void expire(int fd) { sourceHandlers.at(0)->expireForTest(fd); }
  };
  auto network = make_shared<FakePortForwardSocketHandler>();
  auto pipe = make_shared<FakePortForwardSocketHandler>();
  InspectableForwardHandler handler(network, pipe);
  auto connection = make_shared<FakeConnection>();
  PortForwardSourceRequest source;
  source.mutable_source()->set_port(8081);
  source.mutable_destination()->set_port(9091);
  REQUIRE_FALSE(handler.createSource(source, nullptr, -1, -1).has_error());
  const int listener = *network->getEndpointFds(source.source()).begin();
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> data;
  network->queueAccept(listener, 123);
  handler.update(&requests, &data);
  REQUIRE(requests.size() == 1);
  const int oldToken = requests.back().fd();
  handler.expire(123);
  network->queueAccept(listener, 123);
  handler.update(&requests, &data);
  REQUIRE(requests.size() == 2);
  REQUIRE(requests.back().fd() != oldToken);
  PortForwardDestinationResponse late;
  late.set_clientfd(oldToken);
  late.set_socketid(44);
  handler.handlePacket(
      Packet(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE,
             protoToString(late)),
      connection);
  handler.sendDataToSourceOnSocket(44, "wrong");
  REQUIRE(network->writes.count(123) == 0);
  REQUIRE(connection->sentPackets.size() == 1);
  PortForwardDestinationResponse good;
  good.set_clientfd(requests.back().fd());
  good.set_socketid(45);
  handler.handlePacket(
      Packet(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE,
             protoToString(good)),
      connection);
  handler.sendDataToSourceOnSocket(45, "right");
  REQUIRE(network->writes.at(123).back() == "right");
}

TEST_CASE("Late forwarding responses close destinations after source removal",
          "[PortForwardHandler]") {
  auto network = make_shared<FakePortForwardSocketHandler>();
  auto pipe = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(network, pipe);
  auto connection = make_shared<FakeConnection>();
  PortForwardSourceRequest source;
  source.mutable_source()->set_port(8081);
  source.mutable_destination()->set_port(9091);
  REQUIRE_FALSE(handler.createSource(source, nullptr, -1, -1).has_error());
  const int listener = *network->getEndpointFds(source.source()).begin();
  network->queueAccept(listener, 123);
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> data;
  handler.update(&requests, &data);
  REQUIRE(requests.size() == 1);
  REQUIRE(handler.removeSource(source));
  PortForwardDestinationResponse late;
  late.set_clientfd(requests.front().fd());
  late.set_socketid(44);
  handler.handlePacket(
      Packet(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE,
             protoToString(late)),
      connection);
  REQUIRE(connection->sentPackets.size() == 1);
  PortForwardData closed;
  REQUIRE(closed.ParseFromString(connection->sentPackets.front().getPayload()));
  CHECK(closed.socketid() == 44);
  CHECK(closed.sourcetodestination());
  CHECK(closed.closed());
}

namespace {
class ExpiringPortForwardHandler : public PortForwardHandler {
 public:
  using PortForwardHandler::PortForwardHandler;

  void expireSourceFdForTest(int fd) {
    for (auto& handler : sourceHandlers) {
      handler->expireForTest(fd);
    }
  }
};

int createHeldSource(PortForwardHandler& handler,
                     FakePortForwardSocketHandler& networkHandler) {
  PortForwardSourceRequest sourceRequest;
  sourceRequest.mutable_source()->set_port(8080);
  sourceRequest.mutable_destination()->set_port(9090);
  REQUIRE_FALSE(
      handler.createSource(sourceRequest, nullptr, 1000, 1000).has_error());
  auto listenFds = networkHandler.getEndpointFds(sourceRequest.source());
  REQUIRE_FALSE(listenFds.empty());
  return *listenFds.begin();
}

void answerDestinationRequest(PortForwardHandler& handler, int token,
                              int socketId) {
  PortForwardDestinationResponse response;
  response.set_clientfd(token);
  response.set_socketid(socketId);
  handler.handlePacket(
      Packet(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE,
             protoToString(response)),
      make_shared<FakeConnection>());
}
}  // namespace

TEST_CASE("PortForwardHandler holds destination requests while disconnected",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  const int listenFd = createHeldSource(handler, *networkHandler);

  networkHandler->queueAccept(listenFd, 123);
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/false);
  CHECK(requests.empty());
  CHECK(networkHandler->closedFds.empty());

  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].fd() > 0);
  CHECK(requests[0].destination().port() == 9090);

  // The held request was sent once; later updates do not repeat it.
  requests.clear();
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  CHECK(requests.empty());
}

TEST_CASE("PortForwardHandler sends held requests in accept order",
          "[PortForwardHandler]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);
  const int listenFd = createHeldSource(handler, *networkHandler);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  networkHandler->queueAccept(listenFd, 123);
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/false);
  networkHandler->queueAccept(listenFd, 124);
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/false);
  REQUIRE(requests.empty());

  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  REQUIRE(requests.size() == 2);
  answerDestinationRequest(handler, requests[0].fd(), 7);
  answerDestinationRequest(handler, requests[1].fd(), 8);
  handler.sendDataToSourceOnSocket(7, "first");
  handler.sendDataToSourceOnSocket(8, "second");
  CHECK(networkHandler->writes.at(123).back() == "first");
  CHECK(networkHandler->writes.at(124).back() == "second");

  requests.clear();
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  CHECK(requests.empty());
}

TEST_CASE(
    "PortForwardHandler drops held requests that expire while disconnected",
    "[PortForwardHandler]") {
  // A request written while the peer is away is replayed on recovery, long
  // after its connection was closed. One that expires first is never sent.
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  ExpiringPortForwardHandler handler(networkHandler, pipeHandler);
  const int listenFd = createHeldSource(handler, *networkHandler);

  networkHandler->queueAccept(listenFd, 123);
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/false);
  REQUIRE(requests.empty());

  handler.expireSourceFdForTest(123);
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/false);
  CHECK(networkHandler->closedFds == vector<int>{123});

  // A connection accepted after the peer returns is still requested.
  networkHandler->queueAccept(listenFd, 124);
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].destination().port() == 9090);
  answerDestinationRequest(handler, requests[0].fd(), 7);
  handler.sendDataToSourceOnSocket(7, "new");
  CHECK(networkHandler->writes.count(123) == 0);
  CHECK(networkHandler->writes.at(124).back() == "new");
}

namespace {
string makeX11SetupPacket(const string& cookie, bool little = true) {
  string setup(12, '\0');
  setup[0] = little ? 'l' : 'B';
  setup[little ? 2 : 3] = 11;
  setup[little ? 6 : 7] = sizeof(X11AuthProtocol) - 1;
  setup[little ? 8 : 9] = X11CookieSize;
  setup += X11AuthProtocol;
  setup += string(2, '\0');
  setup += cookie;
  return setup;
}
}  // namespace

TEST_CASE("PortForwardHandler X11 destination routing and setup rejection",
          "[PortForwardHandler][X11]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  const string token = string(X11ForwardPrefix) + string(32, 'a');

  SECTION("rejects X11 destination when no X11 forward is configured") {
    PortForwardDestinationRequest req;
    req.set_fd(5);
    req.mutable_destination()->set_name(token);
    auto resp = handler.createDestination(req);
    REQUIRE(resp.has_error());
    CHECK(resp.clientfd() == 5);
    CHECK(networkHandler->connectEndpoints.empty());
    CHECK(pipeHandler->connectEndpoints.empty());
  }

  SECTION("rejects X11 destination on token mismatch or expiry") {
    X11Forward x11;
    x11.destination = token;
    x11.proxyCookie = string(X11CookieSize, 'p');
    x11.localCookie = string(X11CookieSize, 'l');
    x11.endpoint.set_name("127.0.0.1");
    x11.endpoint.set_port(6010);
    handler.setX11Forward(x11);

    PortForwardDestinationRequest wrongToken;
    wrongToken.set_fd(6);
    wrongToken.mutable_destination()->set_name(string(X11ForwardPrefix) +
                                               string(32, 'b'));
    auto resp = handler.createDestination(wrongToken);
    REQUIRE(resp.has_error());
    CHECK(resp.clientfd() == 6);

    x11.expires = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    handler.setX11Forward(x11);
    PortForwardDestinationRequest expired;
    expired.set_fd(7);
    expired.mutable_destination()->set_name(token);
    resp = handler.createDestination(expired);
    REQUIRE(resp.has_error());
    CHECK(resp.clientfd() == 7);
  }

  SECTION(
      "routes TCP X11 destination, rewrites cookie, and closes on bad setup") {
    X11Forward x11;
    x11.destination = token;
    x11.proxyCookie = string(X11CookieSize, 'p');
    x11.localCookie = string(X11CookieSize, 'l');
    x11.endpoint.set_name("127.0.0.1");
    x11.endpoint.set_port(6010);
    handler.setX11Forward(x11);

    networkHandler->connectResults = {70, 71};

    PortForwardDestinationRequest req1;
    req1.set_fd(10);
    req1.mutable_destination()->set_name(token);
    auto resp1 = handler.createDestination(req1);
    REQUIRE_FALSE(resp1.has_error());
    REQUIRE(networkHandler->connectEndpoints.size() == 1);
    CHECK(networkHandler->connectEndpoints[0].name() == "127.0.0.1");
    CHECK(networkHandler->connectEndpoints[0].port() == 6010);

    auto connection = make_shared<FakeConnection>();
    PortForwardData validData;
    validData.set_socketid(resp1.socketid());
    validData.set_sourcetodestination(true);
    validData.set_buffer(makeX11SetupPacket(x11.proxyCookie));
    handler.handlePacket(
        Packet(TerminalPacketType::PORT_FORWARD_DATA, protoToString(validData)),
        connection);
    CHECK(connection->sentPackets.empty());
    REQUIRE(networkHandler->writes[70].size() == 1);
    CHECK(networkHandler->writes[70][0] == makeX11SetupPacket(x11.localCookie));

    // Second connection sends an invalid cookie: handler must close fd and
    // notify peer with closed=true.
    PortForwardDestinationRequest req2;
    req2.set_fd(11);
    req2.mutable_destination()->set_name(token);
    auto resp2 = handler.createDestination(req2);
    REQUIRE_FALSE(resp2.has_error());

    PortForwardData badData;
    badData.set_socketid(resp2.socketid());
    badData.set_sourcetodestination(true);
    badData.set_buffer(makeX11SetupPacket(string(X11CookieSize, 'x')));
    handler.handlePacket(
        Packet(TerminalPacketType::PORT_FORWARD_DATA, protoToString(badData)),
        connection);
    CHECK(networkHandler->writes.count(71) == 0);
    REQUIRE(connection->sentPackets.size() == 1);
    PortForwardData closed;
    REQUIRE(closed.ParseFromString(connection->sentPackets[0].getPayload()));
    CHECK(closed.socketid() == resp2.socketid());
    CHECK_FALSE(closed.sourcetodestination());
    CHECK(closed.closed());
    CHECK(std::find(networkHandler->closedFds.begin(),
                    networkHandler->closedFds.end(),
                    71) != networkHandler->closedFds.end());
  }

  SECTION("routes Unix pipe X11 destination without ssh-agent session bind") {
    X11Forward x11;
    x11.destination = token;
    x11.proxyCookie = string(X11CookieSize, 'p');
    x11.localCookie = string(X11CookieSize, 'l');
    x11.endpoint.set_name("/tmp/.X11-unix/X0");
    handler.setX11Forward(x11);
    handler.setSshAgentSessionBinds("/tmp/.X11-unix/X0", {"dummy-bind"});

    pipeHandler->connectResults = {80};
    PortForwardDestinationRequest req;
    req.set_fd(12);
    req.mutable_destination()->set_name(token);
    auto resp = handler.createDestination(req);
    REQUIRE_FALSE(resp.has_error());
    REQUIRE(pipeHandler->connectEndpoints.size() == 1);
    CHECK(pipeHandler->connectEndpoints[0].name() == "/tmp/.X11-unix/X0");
    CHECK_FALSE(pipeHandler->connectEndpoints[0].has_port());
    CHECK(pipeHandler->writes.count(80) == 0);
  }
}

#ifndef WIN32
TEST_CASE("PortForwardHandler createX11Source allocates loopback display",
          "[PortForwardHandler][X11]") {
  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  PortForwardHandler handler(networkHandler, pipeHandler);

  const string token1 = string(X11ForwardPrefix) + string(32, '1');
  const string token2 = string(X11ForwardPrefix) + string(32, '2');
  const int display1 = handler.createX11Source(token1);
  const int display2 = handler.createX11Source(token2);
  REQUIRE(display1 >= 0);
  REQUIRE(display2 >= 0);
  REQUIRE(display1 != display2);

  // Connecting to 127.0.0.1:(6000 + display1) produces a destination request
  // addressed to token1.
  TcpSocketHandler tcp;
  SocketEndpoint ep;
  ep.set_name("127.0.0.1");
  ep.set_port(6000 + display1);
  int clientFd = tcp.connect(ep);
  REQUIRE(clientFd >= 0);

  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (requests.empty() && std::chrono::steady_clock::now() < deadline) {
    handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
    if (requests.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  tcp.close(clientFd);
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].destination().name() == token1);
  CHECK_FALSE(requests[0].destination().has_port());
}
#endif

TEST_CASE(
    "PortForwardHandler removes socketIdSourceHandlerMap entry on local close",
    "[PortForwardHandler]") {
  class InspectablePortForwardHandler : public PortForwardHandler {
   public:
    using PortForwardHandler::PortForwardHandler;
    size_t sourceSocketMapSize() const {
      return socketIdSourceHandlerMap.size();
    }
  };

  auto networkHandler = make_shared<FakePortForwardSocketHandler>();
  auto pipeHandler = make_shared<FakePortForwardSocketHandler>();
  InspectablePortForwardHandler handler(networkHandler, pipeHandler);
  const int listenFd = createHeldSource(handler, *networkHandler);

  networkHandler->queueAccept(listenFd, 200);
  vector<PortForwardDestinationRequest> requests;
  vector<PortForwardData> dataToSend;
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  REQUIRE(requests.size() == 1);
  answerDestinationRequest(handler, requests[0].fd(), 42);
  REQUIRE(handler.sourceSocketMapSize() == 1);

  // Local source closes (EOF): update() emits closed=true and must also drop
  // the socketIdSourceHandlerMap entry without waiting for a peer echo.
  networkHandler->queueRead(200, 0);
  requests.clear();
  dataToSend.clear();
  handler.update(&requests, &dataToSend, nullptr, /*peerConnected=*/true);
  REQUIRE(dataToSend.size() == 1);
  CHECK(dataToSend[0].socketid() == 42);
  CHECK(dataToSend[0].closed());
  CHECK(handler.sourceSocketMapSize() == 0);
}
