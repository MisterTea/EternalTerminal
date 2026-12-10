#include "Headers.hpp"
#include "TerminalClient.hpp"
#include "TestHeaders.hpp"

#ifndef WIN32
#include <cstdlib>
#include <fstream>
#include <functional>

#include "FakeConsole.hpp"
#include "FakeSshSetupHandler.hpp"
#include "TcpSocketHandler.hpp"
#include "TerminalServer.hpp"
#include "UserTerminalHandler.hpp"
#endif

using namespace et;
using Catch::Matchers::ContainsSubstring;

TEST_CASE("refreshAgentProxyPath creates and retargets agent proxy socket",
          "[TerminalClient]") {
  const string clientId = "test-" + genRandomAlphaNum(12);
  const string target1 = "/tmp/test-agent-sock-1";
  const string target2 = "/tmp/test-agent-sock-2";

  const fs::path expectedDir =
      fs::path(GetTempDirectory()) / ("et-agent-" + clientId);

  // Clean up any stale directory beforehand
  std::error_code ec;
  fs::remove_all(expectedDir, ec);

  string proxyPath1 = refreshAgentProxyPath(clientId, target1);

#ifdef WIN32
  // On Windows, if symlink creation succeeds, proxyPath1 points to agent.sock.
  // If unprivileged/developer-mode disabled, it safely falls back to target1.
  if (proxyPath1 != target1) {
    REQUIRE_THAT(proxyPath1, ContainsSubstring(clientId));
    REQUIRE_THAT(proxyPath1, ContainsSubstring("agent.sock"));
  }
#else
  REQUIRE_THAT(proxyPath1, ContainsSubstring(clientId));
  REQUIRE_THAT(proxyPath1, ContainsSubstring("agent.sock"));
  REQUIRE(fs::is_symlink(proxyPath1));
  REQUIRE(fs::read_symlink(proxyPath1).string() == target1);

  // Verify secure directory permissions (0700)
  struct stat st {};
  REQUIRE(::stat(expectedDir.c_str(), &st) == 0);
  REQUIRE((st.st_mode & 0777) == (S_IRUSR | S_IWUSR | S_IXUSR));
#endif

  // Re-calling refreshAgentProxyPath simulates retargeting after reconnect
  // (Issue #506)
  string proxyPath2 = refreshAgentProxyPath(clientId, target2);
  REQUIRE(proxyPath1 == proxyPath2);

#ifndef WIN32
  REQUIRE(fs::is_symlink(proxyPath2));
  REQUIRE(fs::read_symlink(proxyPath2).string() == target2);
#endif

  fs::remove_all(expectedDir, ec);
}

#ifndef WIN32
namespace {

void requireEventually(const std::function<bool()>& fn, int seconds,
                       const string& what) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < deadline) {
    if (fn()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  FAIL("Timed out waiting for " << what);
}

string agentProxyPathFor(const string& clientId) {
  return (fs::path(GetTempDirectory()) / ("et-agent-" + clientId) /
          "agent.sock")
      .string();
}

string readAgentProxyTarget(const string& clientId) {
  std::error_code ec;
  auto target = fs::read_symlink(agentProxyPathFor(clientId), ec);
  if (ec) {
    return "";
  }
  return target.string();
}

struct EnvVarGuard {
  EnvVarGuard(const char* name, const string& value) : name_(name) {
    const char* previous = ::getenv(name);
    if (previous) {
      previous_ = previous;
      hadPrevious_ = true;
    }
    REQUIRE(::setenv(name, value.c_str(), 1) == 0);
  }
  ~EnvVarGuard() {
    if (hadPrevious_) {
      ::setenv(name_, previous_.c_str(), 1);
    } else {
      ::unsetenv(name_);
    }
  }
  const char* name_;
  string previous_;
  bool hadPrevious_ = false;
};

// Subclass so tests can force the in-process reconnect path that keeps the
// server-side reverse-tunnel destination from the first InitialPayload.
struct TestTerminalClient : public TerminalClient {
  using TerminalClient::TerminalClient;

  void forceReconnect() { connection->closeSocketAndMaybeReconnect(); }
  bool isDisconnected() { return connection->isDisconnected(); }
  int socketFd() { return connection->getSocketFd(); }
};

struct BlackholeSocketHandler : public PipeSocketHandler {
  std::atomic<bool> blackhole{false};
  std::atomic<int> connectCount{0};

  int connect(const SocketEndpoint& endpoint) override {
    connectCount.fetch_add(1);
    blackhole.store(false);
    return PipeSocketHandler::connect(endpoint);
  }

  bool hasData(int fd) override {
    if (blackhole.load()) {
      return false;
    }
    return PipeSocketHandler::hasData(fd);
  }

  ssize_t read(int fd, void* buf, size_t count) override {
    if (blackhole.load()) {
      SetErrno(EAGAIN);
      return -1;
    }
    return PipeSocketHandler::read(fd, buf, count);
  }

  ssize_t write(int fd, const void* buf, size_t count) override {
    if (blackhole.load()) {
      return static_cast<ssize_t>(count);
    }
    return PipeSocketHandler::write(fd, buf, count);
  }
};

struct AgentProxySession {
  string pipeDirectory;
  shared_ptr<PipeSocketHandler> serverSocketHandler;
  shared_ptr<PipeSocketHandler> routerSocketHandler;
  shared_ptr<PipeSocketHandler> consoleSocketHandler;
  shared_ptr<BlackholeSocketHandler> clientSocketHandler;
  shared_ptr<PipeSocketHandler> clientPipeSocketHandler;
  shared_ptr<FakeUserTerminal> fakeUserTerminal;
  shared_ptr<FakeConsole> console;
  shared_ptr<TerminalServer> server;
  shared_ptr<UserTerminalHandler> uth;
  shared_ptr<TestTerminalClient> client;
  thread serverThread;
  thread uthThread;
  thread clientThread;
  string id;
  string passkey;
  SocketEndpoint serverEndpoint;
  SocketEndpoint routerEndpoint;

  AgentProxySession() {
    serverSocketHandler = make_shared<PipeSocketHandler>();
    routerSocketHandler = make_shared<PipeSocketHandler>();
    consoleSocketHandler = make_shared<PipeSocketHandler>();
    clientSocketHandler = make_shared<BlackholeSocketHandler>();
    clientPipeSocketHandler = make_shared<PipeSocketHandler>();

    pipeDirectory = test::makeTempDir("et_agent_proxy");
    routerEndpoint.set_name(pipeDirectory + "/router");
    serverEndpoint.set_name(pipeDirectory + "/server");

    server = make_shared<TerminalServer>(serverSocketHandler, serverEndpoint,
                                         routerSocketHandler, routerEndpoint);
    serverThread = thread([this]() { server->run(); });
    testSleepMicros(200000);

    auto fakeSubprocessUtils = make_shared<FakeSubprocessUtils>();
    auto sshSetupHandler =
        make_shared<FakeSshSetupHandler>(fakeSubprocessUtils);
    auto idpass = sshSetupHandler->SetupSsh("", "localhost", "localhost", 2022,
                                            "", "", false, 0, "", "", {});
    id = idpass.first;
    passkey = idpass.second;

    fakeUserTerminal = make_shared<FakeUserTerminal>(routerSocketHandler);
    uth = make_shared<UserTerminalHandler>(routerSocketHandler,
                                           fakeUserTerminal, true,
                                           routerEndpoint, id + "/" + passkey);
    uthThread = thread([this]() { uth->run(); });
  }

  void startClient(bool forwardSshAgent, bool resumeSavedSession,
                   const string& identityAgent = "",
                   int keepaliveDuration = MAX_CLIENT_KEEP_ALIVE_DURATION) {
    console = make_shared<FakeConsole>(consoleSocketHandler);
    client = make_shared<TestTerminalClient>(
        clientSocketHandler, clientPipeSocketHandler, serverEndpoint, id,
        passkey, console, false, "", "", forwardSshAgent, identityAgent,
        keepaliveDuration, vector<pair<string, string>>(),
        /*noPty=*/false, /*command=*/"", vector<string>(),
        /*stdioForward=*/"", /*maxConnectAttempts=*/3, resumeSavedSession);
    clientThread = thread([this]() { client->run("", false); });
    requireEventually([this]() { return console->isSetup(); }, 30,
                      "console setup");
    requireEventually([this]() { return fakeUserTerminal->isSetup(); }, 30,
                      "user terminal setup");
  }

  void stopClient() {
    if (client) {
      client->shutdown();
      if (clientThread.joinable()) {
        clientThread.join();
      }
      client.reset();
    }
    console.reset();
  }

  ~AgentProxySession() {
    try {
      stopClient();
      if (uth) {
        uth->shutdown();
      }
      if (uthThread.joinable()) {
        uthThread.join();
      }
      uth.reset();
      if (server) {
        // Close fds only after run() stops selecting on them.
        server->shutdown();
        if (serverThread.joinable()) {
          serverThread.join();
        }
        server->shutdownConnections();
        server.reset();
      } else if (serverThread.joinable()) {
        serverThread.join();
      }
      serverSocketHandler.reset();
      routerSocketHandler.reset();
      fakeUserTerminal.reset();
      if (!pipeDirectory.empty()) {
        ::remove((pipeDirectory + "/router").c_str());
        ::remove((pipeDirectory + "/server").c_str());
        test::removeTempDir(pipeDirectory);
      }
      std::error_code ec;
      if (!id.empty()) {
        fs::remove_all(fs::path(GetTempDirectory()) / ("et-agent-" + id), ec);
      }
    } catch (...) {
    }
  }
};

}  // namespace

TEST_CASE("TerminalClient reattach retargets SSH agent proxy",
          "[TerminalClient]") {
  const string sock1 =
      (fs::path(test::makeTempDir("et_agent_sock")) / "agent1.sock").string();
  const string sock2 =
      (fs::path(fs::path(sock1).parent_path()) / "agent2.sock").string();
  // Touch placeholder socket paths so symlink targets exist for debugging.
  { std::ofstream(sock1).close(); }
  { std::ofstream(sock2).close(); }

  {
    AgentProxySession session;
    {
      EnvVarGuard authSock("SSH_AUTH_SOCK", sock1);
      session.startClient(/*forwardSshAgent=*/true,
                          /*resumeSavedSession=*/false);
      REQUIRE(readAgentProxyTarget(session.id) == sock1);
      session.stopClient();
    }

    // Reattach mirrors saved-session attach: forwardSshAgent is false, but the
    // server still has the original reverse-tunnel destination.
    {
      EnvVarGuard authSock("SSH_AUTH_SOCK", sock2);
      session.startClient(/*forwardSshAgent=*/false,
                          /*resumeSavedSession=*/true);
      REQUIRE(readAgentProxyTarget(session.id) == sock2);
      session.stopClient();
    }
  }

  std::error_code ec;
  fs::remove_all(fs::path(sock1).parent_path(), ec);
}

TEST_CASE("TerminalClient in-process reconnect retargets SSH agent proxy",
          "[TerminalClient]") {
  const string sockDir = test::makeTempDir("et_agent_sock");
  const string sock1 = (fs::path(sockDir) / "agent1.sock").string();
  const string sock2 = (fs::path(sockDir) / "agent2.sock").string();
  { std::ofstream(sock1).close(); }
  { std::ofstream(sock2).close(); }

  EnvVarGuard authSock("SSH_AUTH_SOCK", sock1);
  {
    AgentProxySession session;
    session.startClient(/*forwardSshAgent=*/true, /*resumeSavedSession=*/false);
    REQUIRE(readAgentProxyTarget(session.id) == sock1);

    REQUIRE(::setenv("SSH_AUTH_SOCK", sock2.c_str(), 1) == 0);
    session.client->forceReconnect();
    requireEventually([&]() { return !session.client->isDisconnected(); }, 30,
                      "client reconnect");
    requireEventually(
        [&]() { return readAgentProxyTarget(session.id) == sock2; }, 10,
        "agent proxy retarget after reconnect");
  }

  std::error_code ec;
  fs::remove_all(sockDir, ec);
}

TEST_CASE("TerminalClient reconnects after an unknown server packet type",
          "[TerminalClient]") {
  AgentProxySession session;
  session.startClient(/*forwardSshAgent=*/false, /*resumeSavedSession=*/false);

  // The packet type is outside the MAC, so this is what a relabeled packet
  // looks like to the client.
  auto serverSide = session.server->tryGetClientConnection(session.id);
  REQUIRE(serverSide != nullptr);
  serverSide->writePacket(Packet(uint8_t(200), ""));

  session.fakeUserTerminal->simulateTerminalResponse("after");
  requireEventually([&]() { return session.console->hasTerminalData(); }, 30,
                    "terminal output after the unknown packet");
  REQUIRE(session.console->getTerminalData(5) == "after");
}

namespace {
string buildX11Setup(const string& cookie) {
  string setup(12, '\0');
  setup[0] = 'l';
  setup[2] = 11;
  setup[6] = sizeof(X11AuthProtocol) - 1;
  setup[8] = X11CookieSize;
  setup += X11AuthProtocol;
  setup += string(2, '\0');
  setup += cookie;
  return setup;
}

string readExactFromFd(SocketHandler& handler, int fd, size_t count,
                       int timeoutMs = 5000) {
  string result;
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (result.size() < count && std::chrono::steady_clock::now() < deadline) {
    char buf[256];
    ssize_t n =
        handler.read(fd, buf, std::min(sizeof(buf), count - result.size()));
    if (n > 0) {
      result.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  return result;
}
}  // namespace

TEST_CASE(
    "TerminalClient X11 forwarding rewrites cookies and survives reconnect",
    "[TerminalClient][X11]") {
  EnvVarGuard displayGuard("DISPLAY", "");
  EnvVarGuard xauthGuard("XAUTHORITY", "");

  AgentProxySession session;

  // Local mock X11 server listening on a Unix domain socket.
  PipeSocketHandler localX11SocketHandler;
  SocketEndpoint localX11Endpoint;
  localX11Endpoint.set_name(session.pipeDirectory + "/X0");
  auto listenFds = localX11SocketHandler.listen(localX11Endpoint);
  REQUIRE(listenFds.size() == 1);
  const int localListenFd = *listenFds.begin();

  X11Forward x11;
  x11.endpoint = localX11Endpoint;
  x11.destination =
      string(X11ForwardPrefix) + genRandomAlphaNum(X11ForwardTokenSize);
  x11.localCookie = "LOCALCOOKIE12345";
  x11.proxyCookie = "PROXYCOOKIE67890";
  x11.screen = 2;

  string xauthPath;
  string xauthDir;

  {
    session.console = make_shared<FakeConsole>(session.consoleSocketHandler);
    session.client = make_shared<TestTerminalClient>(
        session.clientSocketHandler, session.clientPipeSocketHandler,
        session.serverEndpoint, session.id, session.passkey, session.console,
        false, "", "", false, "", MAX_CLIENT_KEEP_ALIVE_DURATION,
        vector<pair<string, string>>(), /*noPty=*/false, /*command=*/"",
        vector<string>(), /*stdioForward=*/"", /*maxConnectAttempts=*/3,
        /*resumeSavedSession=*/false, std::function<bool()>{},
        std::function<bool(const string&)>{}, nullopt, /*noShell=*/false,
        /*exitOnForwardFailure=*/false, vector<string>{}, x11);
    session.clientThread = thread([&]() { session.client->run("", false); });
    requireEventually([&]() { return session.console->isSetup(); }, 30,
                      "console setup");
    requireEventually([&]() { return session.fakeUserTerminal->isSetup(); }, 30,
                      "user terminal setup");

    // Verify DISPLAY and XAUTHORITY set by TerminalServer.
    const char* dispEnv = ::getenv("DISPLAY");
    const char* xauthEnv = ::getenv("XAUTHORITY");
    REQUIRE(dispEnv != nullptr);
    REQUIRE(xauthEnv != nullptr);
    const string displayStr(dispEnv);
    xauthPath = xauthEnv;
    xauthDir = fs::path(xauthPath).parent_path().string();

    REQUIRE(displayStr.rfind("127.0.0.1:", 0) == 0);
    const auto dotPos = displayStr.find('.', 10);
    REQUIRE(dotPos != string::npos);
    const int displayNum = std::stoi(displayStr.substr(10, dotPos - 10));
    CHECK(displayStr.substr(dotPos + 1) == "2");

    // Verify XAUTHORITY permissions and wire format.
    struct stat fileSt {};
    REQUIRE(::stat(xauthPath.c_str(), &fileSt) == 0);
    CHECK((fileSt.st_mode & 0777) == 0400);
    struct stat dirSt {};
    REQUIRE(::stat(xauthDir.c_str(), &dirSt) == 0);
    CHECK((dirSt.st_mode & 0777) == 0711);

    std::ifstream authFile(xauthPath, std::ios::binary);
    REQUIRE(authFile.good());
    const string authBytes((std::istreambuf_iterator<char>(authFile)),
                           std::istreambuf_iterator<char>());
    string expectedAuth;
    expectedAuth.push_back(static_cast<char>(0xff));
    expectedAuth.push_back(static_cast<char>(0xff));
    auto appendField = [&](const string& f) {
      expectedAuth.push_back(static_cast<char>(f.size() >> 8));
      expectedAuth.push_back(static_cast<char>(f.size() & 0xff));
      expectedAuth += f;
    };
    appendField("");
    appendField(std::to_string(displayNum));
    appendField(X11AuthProtocol);
    appendField(x11.proxyCookie);
    CHECK(authBytes == expectedAuth);

    // Connect a simulated remote X11 client to 127.0.0.1:(6000 + displayNum).
    TcpSocketHandler tcp;
    SocketEndpoint remoteDisplay;
    remoteDisplay.set_name("127.0.0.1");
    remoteDisplay.set_port(6000 + displayNum);
    int remoteAppFd = tcp.connect(remoteDisplay);
    REQUIRE(remoteAppFd >= 0);

    // Send X11 setup with proxyCookie + payload.
    const string setupWithProxy = buildX11Setup(x11.proxyCookie) + "ping1";
    const string expectedLocal = buildX11Setup(x11.localCookie) + "ping1";
    tcp.writeAllOrThrow(remoteAppFd, setupWithProxy.data(),
                        setupWithProxy.size(), false);

    // Accept on local mock X11 socket and verify cookie was rewritten.
    int localAcceptedFd = -1;
    requireEventually(
        [&]() {
          localAcceptedFd = localX11SocketHandler.accept(localListenFd);
          return localAcceptedFd >= 0;
        },
        10, "local X11 accept");
    CHECK(readExactFromFd(localX11SocketHandler, localAcceptedFd,
                          expectedLocal.size()) == expectedLocal);

    // Reply from local X11 server -> remote X11 app.
    const string reply1 = "pong1";
    localX11SocketHandler.writeAllOrThrow(localAcceptedFd, reply1.data(),
                                          reply1.size(), false);
    CHECK(readExactFromFd(tcp, remoteAppFd, reply1.size()) == reply1);

    // Force ET transport reconnect and verify the SAME X11 connection survives!
    session.client->forceReconnect();
    requireEventually([&]() { return !session.client->isDisconnected(); }, 30,
                      "client reconnect");

    const string afterMsg = "ping-after-reconnect";
    tcp.writeAllOrThrow(remoteAppFd, afterMsg.data(), afterMsg.size(), false);
    CHECK(readExactFromFd(localX11SocketHandler, localAcceptedFd,
                          afterMsg.size()) == afterMsg);

    const string afterReply = "pong-after-reconnect";
    localX11SocketHandler.writeAllOrThrow(localAcceptedFd, afterReply.data(),
                                          afterReply.size(), false);
    CHECK(readExactFromFd(tcp, remoteAppFd, afterReply.size()) == afterReply);

    // Open a second remote connection with a WRONG cookie and verify it closes.
    int badAppFd = tcp.connect(remoteDisplay);
    REQUIRE(badAppFd >= 0);
    const string badSetup = buildX11Setup(string(X11CookieSize, 'Z'));
    tcp.writeAllOrThrow(badAppFd, badSetup.data(), badSetup.size(), false);
    bool badClosed = false;
    requireEventually(
        [&]() {
          char c = 0;
          ssize_t n = tcp.read(badAppFd, &c, 1);
          if (n == 0 ||
              (n < 0 && GetErrno() != EAGAIN && GetErrno() != EWOULDBLOCK)) {
            badClosed = true;
          }
          return badClosed;
        },
        10, "bad-cookie X11 connection close");
    CHECK(badClosed);

    tcp.close(badAppFd);
    tcp.close(remoteAppFd);
    localX11SocketHandler.close(localAcceptedFd);
    session.stopClient();
  }

  localX11SocketHandler.stopListening(localX11Endpoint);

  // When the server-side session tears down, X11Authority cleans up its dir.
  session.uth->shutdown();
  requireEventually([&]() { return !fs::exists(xauthDir); }, 10,
                    "X11Authority directory cleanup");
}

TEST_CASE("TerminalServer rejects invalid X11 forwarding requests",
          "[TerminalClient][X11]") {
  AgentProxySession session;

  auto makeValidX11 = []() {
    X11Forward x11;
    x11.endpoint.set_name("/tmp/.X11-unix/X0");
    x11.destination =
        string(X11ForwardPrefix) + genRandomAlphaNum(X11ForwardTokenSize);
    x11.localCookie = string(X11CookieSize, 'l');
    x11.proxyCookie = string(X11CookieSize, 'p');
    x11.screen = 0;
    return x11;
  };

  auto expectServerError = [&](const X11Forward& x11, bool noShell) {
    auto console = make_shared<FakeConsole>(session.consoleSocketHandler);
    REQUIRE_THROWS_WITH(
        TestTerminalClient(
            session.clientSocketHandler, session.clientPipeSocketHandler,
            session.serverEndpoint, session.id, session.passkey, console, false,
            "", "", false, "", MAX_CLIENT_KEEP_ALIVE_DURATION,
            vector<pair<string, string>>(), /*noPty=*/false, /*command=*/"",
            vector<string>(), /*stdioForward=*/"", /*connectTimeout=*/5,
            /*resumeSavedSession=*/false, std::function<bool()>{},
            std::function<bool(const string&)>{}, nullopt, noShell,
            /*exitOnForwardFailure=*/false, vector<string>{}, x11),
        ContainsSubstring("Invalid X11 forwarding request"));
  };

  SECTION("noShell with X11 is rejected") {
    expectServerError(makeValidX11(), /*noShell=*/true);
  }
  SECTION("wrong cookie size is rejected") {
    auto x11 = makeValidX11();
    x11.proxyCookie = "short";
    expectServerError(x11, /*noShell=*/false);
  }
  SECTION("negative screen is rejected") {
    auto x11 = makeValidX11();
    x11.screen = -1;
    expectServerError(x11, /*noShell=*/false);
  }
  SECTION("out of range screen is rejected") {
    auto x11 = makeValidX11();
    x11.screen = 70000;
    expectServerError(x11, /*noShell=*/false);
  }
  SECTION("bad destination prefix is rejected") {
    auto x11 = makeValidX11();
    x11.destination = "badpfx:" + genRandomAlphaNum(X11ForwardTokenSize);
    expectServerError(x11, /*noShell=*/false);
  }
  SECTION("non-alphanumeric destination token is rejected") {
    auto x11 = makeValidX11();
    x11.destination = string(X11ForwardPrefix) + string(31, 'a') + "!";
    expectServerError(x11, /*noShell=*/false);
  }
}

TEST_CASE("TerminalClient rejects servers without X11 forwarding support",
          "[TerminalClient][X11]") {
  // Simulate an older etserver that returns InitialResponse without x11_ready.
  struct LegacyNoX11Server : public ServerConnection {
    using ServerConnection::ServerConnection;
    bool newClient(
        shared_ptr<ServerClientConnection> serverClientState) override {
      worker = thread([serverClientState]() {
        Packet pkt;
        while (!serverClientState->readPacket(&pkt)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        InitialResponse resp;
        // Deliberately omit resp.set_x11_ready(true)
        serverClientState->writePacket(Packet(
            uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(resp)));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      });
      return true;
    }
    ~LegacyNoX11Server() {
      if (worker.joinable()) {
        worker.join();
      }
    }
    thread worker;
  };

  const string dir = test::makeTempDir("et_x11_old_server");
  SocketEndpoint ep;
  ep.set_name(dir + "/server");
  const string id = "abcdefghijklmnop";
  const string passkey = "0123456789abcdef0123456789abcdef";

  auto serverSocketHandler = make_shared<PipeSocketHandler>();
  auto serverConn = make_shared<LegacyNoX11Server>(serverSocketHandler, ep);
  serverConn->addClientKey(id, passkey);

  std::atomic<bool> stopServer{false};
  thread serverThread([&]() {
    auto listenFds = serverSocketHandler->getEndpointFds(ep);
    while (!stopServer.load()) {
      for (int fd : listenFds) {
        if (serverSocketHandler->hasData(fd)) {
          serverConn->acceptNewConnection(fd);
          return;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  X11Forward x11;
  x11.endpoint.set_name("/tmp/.X11-unix/X0");
  x11.destination =
      string(X11ForwardPrefix) + genRandomAlphaNum(X11ForwardTokenSize);
  x11.localCookie = string(X11CookieSize, 'l');
  x11.proxyCookie = string(X11CookieSize, 'p');

  auto console = make_shared<FakeConsole>(make_shared<PipeSocketHandler>());
  REQUIRE_THROWS_WITH(
      TerminalClient(
          make_shared<PipeSocketHandler>(), make_shared<PipeSocketHandler>(),
          ep, id, passkey, console, false, "", "", false, "",
          MAX_CLIENT_KEEP_ALIVE_DURATION, vector<pair<string, string>>(),
          /*noPty=*/false, /*command=*/"", vector<string>(),
          /*stdioForward=*/"", /*connectTimeout=*/5,
          /*resumeSavedSession=*/false, std::function<bool()>{},
          std::function<bool(const string&)>{}, nullopt, /*noShell=*/false,
          /*exitOnForwardFailure=*/false, vector<string>{}, x11),
      ContainsSubstring("The remote etserver does not support X11 forwarding"));

  stopServer.store(true);
  if (serverThread.joinable()) {
    serverThread.join();
  }
  serverConn->shutdown();
  ::remove(ep.name().c_str());
  test::removeTempDir(dir);
}

TEST_CASE("TerminalClient keepalive is not starved by outbound stdin writes",
          "[TerminalClient]") {
  AgentProxySession session;
  session.startClient(/*forwardSshAgent=*/false, /*resumeSavedSession=*/false,
                      /*identityAgent=*/"", /*keepaliveDuration=*/1);
  REQUIRE(session.clientSocketHandler->connectCount.load() == 1);

  // Silently drop traffic to/from the server while continuously sending stdin
  // faster than keepaliveDuration; keepalive must still time out and reconnect.
  session.clientSocketHandler->blackhole.store(true);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (session.clientSocketHandler->connectCount.load() < 2 &&
         std::chrono::steady_clock::now() < deadline) {
    session.console->simulateKeystrokes("x");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  REQUIRE(session.clientSocketHandler->connectCount.load() >= 2);
}
#endif
