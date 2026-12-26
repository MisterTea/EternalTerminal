#include "TerminalServer.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <fstream>
#include <thread>

#include "FdPoller.hpp"
#include "JumphostPending.hpp"
#include "TelemetryService.hpp"
#include "TerminalInterruptDrain.hpp"
#include "TerminalSocket.hpp"
#include "TmuxCcFilter.hpp"
#include "WriteBuffer.hpp"

#define BUF_SIZE (16 * 1024)

namespace et {
namespace {

#ifndef WIN32
class X11Authority {
 public:
  ~X11Authority() {
    if (!directory.empty()) {
      unlink(path().c_str());
      rmdir(directory.c_str());
    }
  }

  string path() const { return directory + "/authority"; }

  void create(const string& display, const string& cookie, uid_t uid,
              gid_t gid) {
    string pattern = GetTempDirectory() + "et_x11_XXXXXX";
    if (!mkdtemp(pattern.data())) {
      throw runtime_error("Could not create the X11 authority directory");
    }
    directory = std::move(pattern);

    // Xauthority wire format, with one FamilyWild entry for this display.
    // The directory remains owned by the daemon so the file cannot be replaced.
    std::ofstream file(path(), std::ios::binary);
    file.put(static_cast<char>(0xff));
    file.put(static_cast<char>(0xff));
    auto field = [&](const string& bytes) {
      file.put(static_cast<char>(bytes.size() >> 8));
      file.put(static_cast<char>(bytes.size() & 0xff));
      file.write(bytes.data(), bytes.size());
    };
    field("");
    field(display);
    field(X11AuthProtocol);
    field(cookie);
    file.close();
    if (!file || chmod(path().c_str(), 0400) != 0 ||
        chown(path().c_str(), uid, gid) != 0 ||
        chmod(directory.c_str(), 0711) != 0) {
      throw runtime_error("Could not prepare the X11 authority file");
    }
  }

 private:
  string directory;
};
#endif

// Returns true when control notifications were just sent and a large
// droppable backlog remains: the caller should wait for client input
// (send-keys) before writing more pane output.
bool drainWriteBufferToClient(WriteBuffer* buf,
                              shared_ptr<ServerClientConnection> conn,
                              int serverClientFd) {
  if (!buf->hasPendingData()) {
    return false;
  }
  buf->promoteControlLines();
  const size_t controlBefore = buf->controlBytesAtFront();
  if (serverClientFd > 0) {
    while (buf->hasPendingData()) {
      if (conn->hasData()) {
        return false;
      }
      if (!isSocketWritable(serverClientFd)) {
        break;
      }
      size_t count = 0;
      const char* data = buf->peekData(&count);
      if (data == nullptr || count == 0) {
        break;
      }
      const bool droppable = buf->controlBytesAtFront() == 0;
      if (droppable && controlBefore > 0 && buf->shouldFlushOnInterrupt()) {
        LOG(INFO) << "Holding " << buf->size()
                  << " droppable bytes for client interrupt";
        return true;
      }
      if (buf->controlBytesAtFront() > 0) {
        count = min(count, buf->controlBytesAtFront());
      } else {
        count = min(count, size_t(BUF_SIZE));
      }
      et::TerminalBuffer tb;
      tb.set_buffer(string(data, count));
      conn->writePacket(
          Packet(TerminalPacketType::TERMINAL_BUFFER, protoToString(tb)));
      buf->consume(count);
    }
    return false;
  }
  // Disconnected: hand leftover output to BackedWriter (64MB cap).
  while (buf->hasPendingData()) {
    if (!conn->canBufferWrite(2 * BUF_SIZE)) {
      break;
    }
    size_t count = 0;
    const char* data = buf->peekData(&count);
    if (data == nullptr || count == 0) {
      break;
    }
    et::TerminalBuffer tb;
    tb.set_buffer(string(data, count));
    conn->writePacket(
        Packet(TerminalPacketType::TERMINAL_BUFFER, protoToString(tb)));
    buf->consume(count);
  }
  return false;
}

void drainDiscardJumphostTerminalBuffers(
    shared_ptr<SocketHandler> terminalSocketHandler, int terminalFd,
    JumphostPending* pending) {
  bool addedTerminal = false;
  while (terminalSocketHandler->hasData(terminalFd)) {
    Packet packet;
    if (!terminalSocketHandler->readPacket(terminalFd, &packet)) {
      continue;
    }
    if (packet.getHeader() == TerminalPacketType::TERMINAL_BUFFER) {
      addedTerminal = true;
    }
    pending->enqueue(packet);
  }
  if (addedTerminal) {
    pending->filterTerminalBuffers();
  }
}

}  // namespace

TerminalServer::TerminalServer(
    std::shared_ptr<SocketHandler> _socketHandler,
    const SocketEndpoint& _serverEndpoint,
    std::shared_ptr<PipeSocketHandler> _pipeSocketHandler,
    const SocketEndpoint& _routerEndpoint)
    : ServerConnection(_socketHandler, _serverEndpoint),
      routerEndpoint(_routerEndpoint) {
  terminalRouter = shared_ptr<UserTerminalRouter>(
      new UserTerminalRouter(_pipeSocketHandler, _routerEndpoint));
}

TerminalServer::~TerminalServer() {}

void TerminalServer::run() {
  LOG(INFO) << "Creating server";
  set<int> serverPortFds = socketHandler->getEndpointFds(serverEndpoint);
  set<int> coreFds = serverPortFds;
  coreFds.insert(terminalRouter->getServerFd());
  FdPoller poller;
  poller.setFds(coreFds);
  uint64_t pendingFdsGeneration = 0;

  if (TelemetryService::exists()) {
    TelemetryService::get()->logToDatadog("Server started", el::Level::Info,
                                          __FILE__, __LINE__);
  }

  while (true) {
    {
      lock_guard<std::mutex> guard(terminalThreadMutex);
      if (halt) {
        break;
      }
    }
    if (const auto pending =
            terminalRouter->pendingRegistrationFds(pendingFdsGeneration)) {
      set<int> watched = coreFds;
      watched.insert(pending->begin(), pending->end());
      // Refresh after retirements too: an accept can recycle a closed fd
      // before the poller has seen its removal.
      poller.setFds(watched, {}, *pending);
    }
    set<int> readyFds = poller.wait(100).readable;
    reapFinishedThreads();
    expireUnclaimedResumes(std::chrono::steady_clock::now());
    for (int i : serverPortFds) {
      if (readyFds.count(i) != 0) {
        acceptNewConnection(i);
      }
    }
    {
      // Pending registrations advance even when the listener has no new peers.
      auto idKeyPair = terminalRouter->acceptNewConnection();
      if (idKeyPair.id.length()) {
        addClientKey(idKeyPair.id, idKeyPair.key);
        if (terminalRouter->isPtyActive(idKeyPair.id) &&
            !clientConnectionExists(idKeyPair.id)) {
          trackUnclaimedResume(idKeyPair.id, std::chrono::steady_clock::now());
        }
      }
    }
  }

  shutdown();
  vector<shared_ptr<thread>> remainingThreads;
  {
    lock_guard<std::mutex> guard(terminalThreadMutex);
    halt = true;
    remainingThreads.swap(terminalThreads);
    finishedTerminalThreadIds.clear();
  }
  for (auto& it : remainingThreads) {
    if (it->joinable()) {
      it->join();
    }
  }
}

void TerminalServer::markCurrentThreadFinished() {
  lock_guard<std::mutex> guard(terminalThreadMutex);
  finishedTerminalThreadIds.insert(std::this_thread::get_id());
}

void TerminalServer::reapFinishedThreads() {
  vector<shared_ptr<thread>> toJoin;
  {
    lock_guard<std::mutex> guard(terminalThreadMutex);
    if (finishedTerminalThreadIds.empty()) {
      return;
    }
    auto it = terminalThreads.begin();
    while (it != terminalThreads.end()) {
      const auto tid = (*it)->get_id();
      auto finishedIt = finishedTerminalThreadIds.find(tid);
      if (finishedIt != finishedTerminalThreadIds.end()) {
        finishedTerminalThreadIds.erase(finishedIt);
        toJoin.push_back(std::move(*it));
        it = terminalThreads.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& t : toJoin) {
    if (t->joinable()) {
      t->join();
    }
  }
}

void TerminalServer::trackUnclaimedResume(
    const string& id, std::chrono::steady_clock::time_point now) {
  unclaimedResumes.emplace(id, now);
}

void TerminalServer::expireUnclaimedResumes(
    std::chrono::steady_clock::time_point now) {
  if (disconnectTimeoutSec <= 0) {
    unclaimedResumes.clear();
    return;
  }
  // Never expire before the recovery grace a returning client was promised.
  const auto timeout = std::chrono::seconds(
      std::max(disconnectTimeoutSec, recoveryGraceSeconds));
  for (auto it = unclaimedResumes.begin(); it != unclaimedResumes.end();) {
    const string id = it->first;
    if (!terminalRouter->isPtyActive(id)) {
      it = unclaimedResumes.erase(it);
      continue;
    }
    {
      lock_guard<std::recursive_mutex> guard(classMutex);
      if (clientConnectionExists(id)) {
        // Its pump now owns the disconnect deadline.
        it = unclaimedResumes.erase(it);
        continue;
      }
      if (now - it->second < timeout) {
        ++it;
        continue;
      }
      // Hold classMutex so a reconnect can't slip in; with no connection,
      // removeClient doesn't block.
      removeClient(id);
    }
    LOG(INFO) << "Disconnect timeout (" << timeout.count()
              << "s) elapsed; closing resumed terminal session " << id;
    terminalRouter->closeTerminal(id);
    it = unclaimedResumes.erase(it);
  }
}

void TerminalServer::runJumpHost(
    shared_ptr<ServerClientConnection> serverClientState,
    const InitialPayload& payload, const TerminalUserInfo& userInfo) {
  InitialResponse response;
  serverClientState->writePacket(
      Packet(uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
  // set thread name
  el::Helpers::setThreadName(serverClientState->getId());
  bool run = true;

  int terminalFd = userInfo.fd();
  shared_ptr<SocketHandler> terminalSocketHandler =
      terminalRouter->getSocketHandler();
  FdPoller poller;

  terminalSocketHandler->writePacket(
      terminalFd,
      Packet(TerminalPacketType::JUMPHOST_INIT, protoToString(payload)));

  const bool pipeMode = payload.no_pty();
  JumphostPending pending;
  string jumphostInterruptCarry;
  bool holdDroppableForClient = false;

  while (true) {
    {
      lock_guard<std::mutex> guard(terminalThreadMutex);
      if (halt || !run || serverClientState->isShuttingDown()) {
        break;
      }
    }
    if (!terminalRouter->isCurrentRegistration(serverClientState->getId(),
                                               terminalFd)) {
      LOG(INFO) << "Terminal registration superseded for "
                << serverClientState->getId();
      break;
    }

    set<int> readFds;
    set<int> writeFds;
    set<int> refreshFds;
    auto socketLock = serverClientState->lockSocket();
    int serverClientFd = serverClientState->getSocketFd();
    const bool connected = serverClientFd > 0;
    // Connected: bound the userspace queue. Disconnected: keep today's
    // 64MB BackedWriter path so long-running jobs do not stall.
    bool readTerminal = connected
                            ? pending.canAcceptMore()
                            : serverClientState->canBufferWrite(2 * BUF_SIZE);
    if (readTerminal && !holdDroppableForClient) {
      readFds.insert(terminalFd);
    }
    if (connected) {
      getSocketHandler()->minimizeKernelBuffering(serverClientFd);
      readFds.insert(serverClientFd);
      // A reconnect can hand back the same fd number for a new socket.
      refreshFds.insert(serverClientFd);
      if (!pending.empty() && !holdDroppableForClient) {
        writeFds.insert(serverClientFd);
      }
    }
    poller.setFds(readFds, writeFds, refreshFds);
    socketLock.unlock();
    // Write readiness only needs to wake the loop; the drain below re-checks
    // it per write.
    const set<int> readyFds = poller.wait(100).readable;
    if (!terminalRouter->isCurrentRegistration(serverClientState->getId(),
                                               terminalFd)) {
      LOG(INFO) << "Terminal registration superseded for "
                << serverClientState->getId();
      break;
    }

    try {
      // Read client input before draining, so Ctrl+C can drop the backlog
      // instead of losing the race to a writable socket.
      if (serverClientFd > 0 && readyFds.count(serverClientFd) != 0) {
        VLOG(4) << "Jumphost socket is ready";
        if (serverClientState->hasData()) {
          VLOG(4) << "Jumphost serverClientState has data";
          Packet packet;
          if (serverClientState->readPacket(&packet)) {
            if (packet.getHeader() == TerminalPacketType::TERMINAL_BUFFER) {
              et::TerminalBuffer tb =
                  stringToProto<et::TerminalBuffer>(packet.getPayload());
              if (!pipeMode &&
                  (WriteBuffer::containsInterruptByte(tb.buffer()) ||
                   tmuxCcInputRequestsInterrupt(jumphostInterruptCarry,
                                                tb.buffer()))) {
                size_t dropped = pending.flushTerminalBuffersIfLarge();
                if (dropped > 0) {
                  LOG(INFO)
                      << "Flushed " << dropped
                      << " bytes of jumphost terminal output on interrupt";
                  drainDiscardJumphostTerminalBuffers(terminalSocketHandler,
                                                      terminalFd, &pending);
                } else {
                  LOG(INFO) << "Jumphost interrupt with only " << pending.size()
                            << " buffered bytes";
                }
              }
              if (!pipeMode) {
                tmuxCcRetainIncompleteLine(&jumphostInterruptCarry,
                                           tb.buffer());
              }
            }
            try {
              terminalSocketHandler->writePacket(terminalFd, packet);
              VLOG(4) << "Jumphost wrote to router " << terminalFd;
            } catch (const std::runtime_error& ex) {
              LOG(INFO)
                  << "Unix socket died between global daemon and terminal "
                     "router: "
                  << ex.what();
              run = false;
              break;
            }
          }
        }
      }

      serverClientFd = serverClientState->getSocketFd();
      const bool stillConnected = serverClientFd > 0;
      if (holdDroppableForClient) {
        holdDroppableForClient = false;
      } else {
        holdDroppableForClient = pending.drainToClient(
            serverClientState.get(), stillConnected ? serverClientFd : -1);
      }

      if (readyFds.count(terminalFd) != 0) {
        try {
          Packet packet;
          if (terminalSocketHandler->readPacket(terminalFd, &packet)) {
            if (packet.getHeader() ==
                    TerminalPacketType::TERMINAL_EXIT_STATUS &&
                !payload.supports_exit_status()) {
              LOG(INFO) << "Dropping jumphost terminal exit status for a "
                           "client that did not request it";
            } else if (stillConnected) {
              pending.enqueue(packet);
              if (!holdDroppableForClient) {
                holdDroppableForClient = pending.drainToClient(
                    serverClientState.get(), serverClientFd);
              }
            } else {
              serverClientState->writePacket(packet);
            }
          }
        } catch (const std::runtime_error& ex) {
          LOG(INFO) << "Terminal session ended" << ex.what();
          run = false;
          break;
        }
      }
    } catch (const runtime_error& re) {
      STERROR << "Jumphost Error: " << re.what();
      CLOG(INFO, "stderr") << "ERROR: " << re.what();
      serverClientState->closeSocket();
    }
  }
}

void TerminalServer::runTerminal(
    shared_ptr<ServerClientConnection> serverClientState,
    const InitialPayload& payload, const TerminalUserInfo& userInfo,
    bool resume, bool* terminalEofOut) {
  InitialResponse response;
  shared_ptr<SocketHandler> serverSocketHandler = getSocketHandler();
  auto pipeSocketHandler = make_shared<PipeSocketHandler>();
  shared_ptr<PortForwardHandler> portForwardHandler(new PortForwardHandler(
      serverSocketHandler, pipeSocketHandler, userInfo.uid(), userInfo.gid()));
#ifndef WIN32
  X11Authority x11Authority;
#endif
  map<string, string> environmentVariables;

  for (const auto& envVar : payload.environmentvariables()) {
    environmentVariables[envVar.first] = envVar.second;
    LOG(INFO) << "SetEnv: " << envVar.first << "=" << envVar.second;
  }

  const bool pipeMode = payload.no_pty();
  const bool noShell = payload.no_shell();
  if (!resume) {
    if (pipeMode && noShell) {
      response.set_error("no_pty and no_shell cannot both be set");
      serverClientState->writePacket(Packet(
          uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
      return;
    }
    if (payload.has_x11()) {
      try {
#ifdef WIN32
        throw runtime_error("X11 forwarding is unavailable on Windows servers");
#else
        const auto& x11 = payload.x11();
        if (noShell || x11.cookie().size() != X11CookieSize ||
            x11.screen() < 0 || x11.screen() > 65535 ||
            x11.destination().size() !=
                X11ForwardPrefix.size() + X11ForwardTokenSize ||
            !x11.destination().starts_with(X11ForwardPrefix) ||
            x11.destination().find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ012345678"
                "9",
                X11ForwardPrefix.size()) != string::npos) {
          throw runtime_error("Invalid X11 forwarding request");
        }
        const string display = std::to_string(
            portForwardHandler->createX11Source(x11.destination()));
        x11Authority.create(display, x11.cookie(), userInfo.uid(),
                            userInfo.gid());
        environmentVariables["DISPLAY"] =
            "127.0.0.1:" + display + "." + std::to_string(x11.screen());
        environmentVariables["XAUTHORITY"] = x11Authority.path();
        response.set_x11_ready(true);
#endif
      } catch (const std::runtime_error& error) {
        response.set_error(error.what());
        serverClientState->writePacket(Packet(
            uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
        return;
      }
    }
    vector<string> pipePaths;
    for (const PortForwardSourceRequest& pfsr : payload.reversetunnels()) {
      string sourceName;
      PortForwardSourceResponse pfsresponse;
      if (pfsr.has_environmentvariable()) {
        pfsresponse = portForwardHandler->createSource(
            pfsr, &sourceName, userInfo.uid(), userInfo.gid());
      } else {
        pfsresponse = portForwardHandler->createSource(
            pfsr, nullptr, userInfo.uid(), userInfo.gid());
      }
      if (pfsresponse.has_error()) {
        InitialResponse response;
        response.set_error(pfsresponse.error());
        serverClientState->writePacket(Packet(
            uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
        return;
      }
      if (pfsr.has_environmentvariable()) {
        environmentVariables[pfsr.environmentvariable()] = sourceName;
        pipePaths.push_back(sourceName);
      }
    }
    if (pipeMode && (!payload.has_command() || payload.command().empty())) {
      response.set_error("no_pty requires a non-empty command");
      serverClientState->writePacket(Packet(
          uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
      return;
    }
    serverClientState->writePacket(Packet(
        uint8_t(EtPacketType::INITIAL_RESPONSE), protoToString(response)));
  }

  // Set thread name
  el::Helpers::setThreadName(serverClientState->getId());
  // Whether the TE should keep running.
  bool run = true;
  bool killRequested = false;
  bool terminalEof = false;

  int terminalFd = userInfo.fd();
  shared_ptr<SocketHandler> terminalSocketHandler =
      terminalRouter->getSocketHandler();
  FdPoller poller;
  TerminalSocketRequests terminalSockets(
      userInfo, *pipeSocketHandler, *portForwardHandler, *serverClientState);
  uint64_t forwardFdsGeneration = portForwardHandler->getForwardFdsGeneration();

  if (!resume) {
    TermInit termInit;
    termInit.set_hadreversetunnels(payload.reversetunnels_size() > 0 ||
                                   payload.has_x11());
    if (payload.has_disconnect_timeout_seconds()) {
      termInit.set_disconnect_timeout_seconds(
          payload.disconnect_timeout_seconds());
    }
    for (auto& it : environmentVariables) {
      *(termInit.add_environmentnames()) = it.first;
      *(termInit.add_environmentvalues()) = it.second;
    }
    if (pipeMode) {
      termInit.set_no_pty(true);
      termInit.set_command(payload.command());
    }
    if (noShell) {
      termInit.set_no_shell(true);
    }
    terminalSocketHandler->writePacket(
        terminalFd,
        Packet(TerminalPacketType::TERMINAL_INIT, protoToString(termInit)));
  }

  if (resume && userInfo.hadreversetunnels()) {
    TerminalBuffer notice;
    notice.set_buffer(
        "et: port forwards were not restored across the server restart; "
        "reconnect to re-establish\r\n");
    serverClientState->writePacket(
        Packet(TerminalPacketType::TERMINAL_BUFFER, protoToString(notice)));
  }

  WriteBuffer terminalOutputBuffer;
  // Non-buffer packets saved during interrupt drain for the dispatch path.
  std::deque<Packet> terminalPendingPackets;
  string clientInterruptCarry;
  bool holdDroppableForClient = false;
  DisconnectDeadline disconnectedSince;
  const int disconnectTimeoutForSession =
      sessionDisconnectTimeoutSec(disconnectTimeoutSec, payload);

  while (run) {
    {
      lock_guard<std::mutex> guard(terminalThreadMutex);
      if (halt || serverClientState->isShuttingDown()) {
        break;
      }
    }
    if (!terminalRouter->isCurrentRegistration(serverClientState->getId(),
                                               terminalFd)) {
      // UserTerminalRouter::acceptNewConnection supersedes the old pipe when a
      // live terminal re-registers (deferring close until this pump releases
      // it). Exit promptly so the client hands off to the replacement pump even
      // if terminalFd is not currently being polled.
      LOG(INFO) << "Terminal registration superseded for "
                << serverClientState->getId();
      terminalEof = true;
      break;
    }

    // Collect forward fds before locking the connection. Packet handling can
    // hold the forwarding mutex while writing to the connection.
    set<int> pfFds;
    uint64_t currentForwardFdsGeneration;
    portForwardHandler->getForwardFds(&pfFds, &currentForwardFdsGeneration);

    set<int> readFds;
    set<int> writeFds;
    set<int> refreshFds;
    auto socketLock = serverClientState->lockSocket();
    int serverClientFd = serverClientState->getSocketFd();
    const bool connected = serverClientFd > 0;
    bool readTerminal;
    if (pipeMode) {
      // Packet-framed pipe output skips WriteBuffer; bound via BackedWriter.
      readTerminal =
          connected ? true : serverClientState->canBufferWrite(2 * BUF_SIZE);
    } else {
      // Connected: stage in WriteBuffer (16MB cap). Disconnected: today's
      // 64MB BackedWriter path, so a job keeps running after the laptop
      // closes.
      readTerminal = connected
                         ? terminalOutputBuffer.canAcceptMore()
                         : serverClientState->canBufferWrite(2 * BUF_SIZE);
    }
    if (readTerminal && !holdDroppableForClient) {
      readFds.insert(terminalFd);
    }
    if (connected) {
      // Reapply every iteration: reconnect replaces the socket, kernel
      // tuning is per-socket, and fd numbers are reused.
      serverSocketHandler->minimizeKernelBuffering(serverClientFd);
      readFds.insert(serverClientFd);
      refreshFds.insert(serverClientFd);
      if (!pipeMode && terminalOutputBuffer.hasPendingData() &&
          !holdDroppableForClient) {
        writeFds.insert(serverClientFd);
      }
    }
    // Include port forward sockets for low-latency forwarding.
    readFds.insert(pfFds.begin(), pfFds.end());
    terminalSockets.addFds(readFds, writeFds, refreshFds);

    // Any open or close since the last pass may have recycled an fd number.
    if (currentForwardFdsGeneration != forwardFdsGeneration) {
      refreshFds.insert(pfFds.begin(), pfFds.end());
      forwardFdsGeneration = currentForwardFdsGeneration;
    }
    poller.setFds(readFds, writeFds, refreshFds);
    socketLock.unlock();
    auto ready = poller.wait(100);
    if (!terminalRouter->isCurrentRegistration(serverClientState->getId(),
                                               terminalFd)) {
      LOG(INFO) << "Terminal registration superseded for "
                << serverClientState->getId();
      terminalEof = true;
      break;
    }
    auto& readyFds = ready.readable;

    try {
      terminalSockets.update(readyFds, ready.writable);
      // Handle client input before draining the output queue. Otherwise a
      // writable socket (fast client, or a client just resumed) sends the
      // whole backlog before Ctrl+C is read, and flushIfLarge sees nothing.
      if (serverClientFd > 0 && (readyFds.count(serverClientFd) != 0 ||
                                 serverClientState->hasData())) {
        VLOG(3) << "ServerClientFd is ready";
        // A continuous stream of client packets must still leave time to
        // forward terminal output and exit status in this iteration.
        constexpr size_t maxClientPacketsPerIteration = 64;
        size_t clientPacketsProcessed = 0;
        while (clientPacketsProcessed < maxClientPacketsPerIteration &&
               serverClientState->hasData()) {
          VLOG(3) << "ServerClientState has data";
          Packet packet;
          if (!serverClientState->readPacket(&packet)) {
            break;
          }
          ++clientPacketsProcessed;
          uint8_t packetType = packet.getHeader();
          if (packetType == et::TerminalPacketType::PORT_FORWARD_DATA ||
              packetType ==
                  et::TerminalPacketType::PORT_FORWARD_DESTINATION_REQUEST ||
              packetType ==
                  et::TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE) {
            portForwardHandler->handlePacket(packet, serverClientState,
                                             &terminalSockets);
            continue;
          }
          switch (packetType) {
            case et::TerminalPacketType::TERMINAL_BUFFER: {
              // Read from the server and write to our fake terminal
              et::TerminalBuffer tb =
                  stringToProto<et::TerminalBuffer>(packet.getPayload());
              VLOG(2) << "Got bytes from client: " << tb.buffer().length()
                      << " "
                      << serverClientState->getReader()->getSequenceNumber();
              if (!pipeMode &&
                  (WriteBuffer::containsInterruptByte(tb.buffer()) ||
                   tmuxCcInputRequestsInterrupt(clientInterruptCarry,
                                                tb.buffer()))) {
                LOG(INFO) << "Interrupt from client (" << tb.buffer().size()
                          << " bytes), WriteBuffer="
                          << terminalOutputBuffer.size();
                size_t dropped = terminalOutputBuffer.flushIfLarge();
                if (dropped > 0) {
                  LOG(INFO) << "Flushed " << dropped
                            << " bytes of terminal output on interrupt";
                  drainDiscardReadableBytes(terminalSocketHandler, terminalFd,
                                            &terminalOutputBuffer,
                                            &terminalPendingPackets);
                }
              }
              if (!pipeMode) {
                tmuxCcRetainIncompleteLine(&clientInterruptCarry, tb.buffer());
              }
              // PTY may already be gone (EOF/`finishSession`); do not close the
              // client here — fall through so TERMINAL_EXIT_STATUS can still be
              // forwarded for `et --command`.
              try {
                char c = TERMINAL_BUFFER;
                terminalSocketHandler->writeAllOrThrow(terminalFd, &c,
                                                       sizeof(char), false);
                terminalSocketHandler->writeProto(terminalFd, tb, false);
              } catch (const std::runtime_error& ex) {
                LOG(INFO) << "Terminal gone while writing client buffer: "
                          << ex.what();
              }
              break;
            }
            case et::TerminalPacketType::KEEP_ALIVE: {
              // Echo keepalive back to client
              LOG(INFO) << "Got keep alive";
              serverClientState->writePacket(
                  Packet(TerminalPacketType::KEEP_ALIVE, ""));
              break;
            }
            case et::TerminalPacketType::TERMINAL_INFO: {
              LOG(INFO) << "Got terminal info";
              et::TerminalInfo ti =
                  stringToProto<et::TerminalInfo>(packet.getPayload());
              if (ti.command() == TerminalInfo::KILL_SESSION &&
                  ti.commandversion() == SESSION_KILL_COMMAND_VERSION) {
                killRequested = true;
              }
              // Same as TERMINAL_BUFFER: a late resize must not tear down the
              // client before EXIT_STATUS is forwarded.
              try {
                char c = TERMINAL_INFO;
                terminalSocketHandler->writeAllOrThrow(terminalFd, &c,
                                                       sizeof(char), false);
                terminalSocketHandler->writeProto(terminalFd, ti, false);
              } catch (const std::runtime_error& ex) {
                LOG(INFO) << "Terminal gone while applying TERMINAL_INFO: "
                          << ex.what();
              }
              break;
            }
            case et::TerminalPacketType::TERMINAL_CLOSE: {
              char c = TERMINAL_CLOSE;
              terminalSocketHandler->writeAllOrThrow(terminalFd, &c,
                                                     sizeof(char), false);
              run = false;
              break;
            }
            default:
              LOG(WARNING) << "Rejecting untrusted packet type from client: "
                           << int(packetType) << "; closing connection";
              serverClientState->closeSocket();
              run = false;
              break;
          }
        }
      }

      // The client may have disconnected while we were reading its packets.
      // Re-check so leftover WriteBuffer goes to BackedWriter (64MB) instead
      // of staying gated on the connected 16MB cap.
      serverClientFd = serverClientState->getSocketFd();
      const bool stillConnected = serverClientFd > 0;
      if (disconnectDeadlineReached(
              &disconnectedSince, std::chrono::steady_clock::now(),
              stillConnected, disconnectTimeoutForSession) &&
          serverClientState->claimDisconnectedExpiry()) {
        LOG(INFO) << "Disconnect timeout (" << disconnectTimeoutForSession
                  << "s) elapsed; closing terminal session "
                  << serverClientState->getId();
        try {
          char c = TERMINAL_CLOSE;
          terminalSocketHandler->writeAllOrThrow(terminalFd, &c, sizeof(char),
                                                 false);
        } catch (const std::runtime_error& ex) {
          LOG(INFO) << "Failed to notify terminal of disconnect timeout: "
                    << ex.what();
        }
        run = false;
        break;
      }
      if (!pipeMode) {
        if (holdDroppableForClient) {
          // Already waited one select for send-keys. Resume droppable
          // drain only after that wait; do not write flood in this gap.
          holdDroppableForClient = false;
        } else {
          holdDroppableForClient =
              drainWriteBufferToClient(&terminalOutputBuffer, serverClientState,
                                       stillConnected ? serverClientFd : -1);
        }
      }

      // Packet-framed terminal output and session exit status from etterminal.
      // Also dispatch non-buffer packets preserved during interrupt drain.
      auto handleTerminalPacket = [&](const Packet& packet) {
        const uint8_t header = packet.getHeader();
        if (header == TerminalPacketType::TERMINAL_EXIT_STATUS) {
          if (!payload.supports_exit_status()) {
            LOG(INFO) << "Dropping terminal exit status for a client "
                         "that did not request it";
          } else {
            if (!pipeMode) {
              // Flush pending output so the client sees bytes before status.
              holdDroppableForClient = drainWriteBufferToClient(
                  &terminalOutputBuffer, serverClientState,
                  stillConnected ? serverClientFd : -1);
            }
            serverClientState->writePacket(packet);
            LOG(INFO) << "Forwarded terminal exit status";
          }
        } else if (pipeMode) {
          // Preserve is_stderr framing for the raw command channel.
          serverClientState->writePacket(packet);
        } else if (header == TerminalPacketType::TERMINAL_BUFFER) {
          et::TerminalBuffer tb =
              stringToProto<et::TerminalBuffer>(packet.getPayload());
          VLOG(2) << "Sending bytes from terminal: " << tb.buffer().size()
                  << " " << serverClientState->getWriter()->getSequenceNumber();
          if (stillConnected) {
            terminalOutputBuffer.enqueue(tb.buffer());
            if (!holdDroppableForClient) {
              holdDroppableForClient = drainWriteBufferToClient(
                  &terminalOutputBuffer, serverClientState, serverClientFd);
            }
          } else {
            serverClientState->writePacket(packet);
          }
        } else {
          LOG(WARNING) << "Unexpected packet from terminal: " << int(header);
        }
      };

      try {
        while (!terminalPendingPackets.empty()) {
          Packet packet = terminalPendingPackets.front();
          terminalPendingPackets.pop_front();
          handleTerminalPacket(packet);
        }
        if (readyFds.count(terminalFd) != 0) {
          Packet packet;
          if (terminalSocketHandler->readPacket(terminalFd, &packet)) {
            handleTerminalPacket(packet);
          }
        }
      } catch (const std::runtime_error& ex) {
        LOG(INFO) << (pipeMode ? "Pipe command session ended: "
                               : "Terminal session ended: ")
                  << ex.what();
        // A killed terminal won't re-register, so skip the replacement wait.
        terminalEof = !killRequested;
        if (killRequested) {
          serverClientState->writePacket(
              Packet(TerminalPacketType::KEEP_ALIVE, SESSION_KILL_ACK));
        }
        run = false;
        break;
      }

      vector<PortForwardDestinationRequest> requests;
      vector<PortForwardData> dataToSend;
      portForwardHandler->update(&requests, &dataToSend, &readyFds,
                                 !serverClientState->isDisconnected());
      for (auto& pfr : requests) {
        serverClientState->writePacket(
            Packet(TerminalPacketType::PORT_FORWARD_DESTINATION_REQUEST,
                   protoToString(pfr)));
      }
      for (auto& pwd : dataToSend) {
        serverClientState->writePacket(
            Packet(TerminalPacketType::PORT_FORWARD_DATA, protoToString(pwd)));
      }
    } catch (const runtime_error& re) {
      STERROR << "Error: " << re.what();
      CLOG(INFO, "stderr") << "Error: " << re.what();
      serverClientState->closeSocket();
      // recoverClient() resumes this session after a transient disconnect.
    }
  }
  *terminalEofOut = terminalEof;
}

void TerminalServer::handleConnection(
    shared_ptr<ServerClientConnection> serverClientState) {
  struct ThreadExitGuard {
    TerminalServer* server;
    ~ThreadExitGuard() { server->markCurrentThreadFinished(); }
  } exitGuard{this};
  struct TerminalClaimGuard {
    shared_ptr<UserTerminalRouter> router;
    int fd = -1;
    ~TerminalClaimGuard() {
      if (fd >= 0) {
        router->releaseTerminal(fd);
      }
    }
  } claimGuard{terminalRouter};
  std::optional<TerminalUserInfo> userInfo;
  bool terminalEof = false;
  try {
    Packet packet;
    const time_t initialPayloadDeadline = time(NULL) + initialPayloadTimeoutSec;
    while (!serverClientState->readPacket(&packet)) {
      bool halted;
      {
        lock_guard<std::mutex> guard(terminalThreadMutex);
        halted = halt;
      }
      // Every exit matters: without them this thread spins forever on a client
      // that never speaks, and run() blocks on join() at shutdown.
      if (halted || serverClientState->isShuttingDown() ||
          time(NULL) > initialPayloadDeadline) {
        LOG(WARNING) << "Giving up waiting for the initial packet from "
                     << serverClientState->getId();
        removeClient(serverClientState->getId());
        return;
      }
      LOG_EVERY_N(10, INFO) << "Waiting for initial packet...";
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (packet.getHeader() != EtPacketType::INITIAL_PAYLOAD) {
      throw std::runtime_error("Expected INITIAL_PAYLOAD but got header " +
                               to_string(int(packet.getHeader())));
    }
    InitialPayload payload = stringToProto<InitialPayload>(packet.getPayload());
    userInfo = terminalRouter->claimInfoForConnection(serverClientState);
    if (userInfo) {
      claimGuard.fd = userInfo->fd();
    }
    if (!userInfo) {
      LOG(ERROR) << "Client failed to bind to terminal router";
    } else if (payload.jumphost()) {
      LOG(INFO) << "RUNNING JUMPHOST";
      runJumpHost(serverClientState, payload, *userInfo);
    } else {
      LOG(INFO) << "RUNNING TERMINAL";
      runTerminal(serverClientState, payload, *userInfo, /*resume=*/false,
                  &terminalEof);
    }
  } catch (const std::exception& ex) {
    LOG(ERROR) << "Terminal thread failed: " << ex.what();
  }

  finishSession(serverClientState, userInfo, terminalEof);
}

bool TerminalServer::newClient(
    shared_ptr<ServerClientConnection> serverClientState) {
  reapFinishedThreads();
  lock_guard<std::mutex> guard(terminalThreadMutex);
  auto t = make_shared<thread>(&TerminalServer::handleConnection, this,
                               serverClientState);
  terminalThreads.push_back(t);
  return true;
}

bool TerminalServer::shouldResumeAsReturning(const string& clientId) {
  return terminalRouter->isPtyActive(clientId);
}

void TerminalServer::resumeClient(
    shared_ptr<ServerClientConnection> serverClientState) {
  reapFinishedThreads();
  lock_guard<std::mutex> guard(terminalThreadMutex);
  shared_ptr<thread> t = shared_ptr<thread>(new thread(
      &TerminalServer::handleConnectionResume, this, serverClientState));
  terminalThreads.push_back(t);
}

void TerminalServer::handleConnectionResume(
    shared_ptr<ServerClientConnection> serverClientState) {
  struct ThreadExitGuard {
    TerminalServer* server;
    ~ThreadExitGuard() { server->markCurrentThreadFinished(); }
  } exitGuard{this};
  struct TerminalClaimGuard {
    shared_ptr<UserTerminalRouter> router;
    int fd = -1;
    ~TerminalClaimGuard() {
      if (fd >= 0) {
        router->releaseTerminal(fd);
      }
    }
  } claimGuard{terminalRouter};
  std::optional<TerminalUserInfo> userInfo;
  bool terminalEof = false;
  try {
    userInfo = terminalRouter->claimInfoForConnection(serverClientState);
    if (userInfo) {
      claimGuard.fd = userInfo->fd();
    }
    if (!userInfo) {
      LOG(ERROR) << "Resuming client failed to bind to terminal router";
    } else {
      LOG(INFO) << "RESUMING TERMINAL";
      // Clients that reconnect after a reset skip InitialPayload, so restore
      // the per-session disconnect timeout etterminal preserved in userInfo.
      InitialPayload payload;
      if (userInfo->has_disconnect_timeout_seconds()) {
        payload.set_disconnect_timeout_seconds(
            userInfo->disconnect_timeout_seconds());
      }
      runTerminal(serverClientState, payload, *userInfo, /*resume=*/true,
                  &terminalEof);
    }
  } catch (const std::exception& ex) {
    LOG(ERROR) << "Resumed terminal thread failed: " << ex.what();
  }

  finishSession(serverClientState, userInfo, terminalEof);
}

void TerminalServer::finishSession(
    const shared_ptr<ServerClientConnection>& serverClientState,
    const std::optional<TerminalUserInfo>& userInfo, bool terminalEof) {
  const string id = serverClientState->getId();
  // On a server halt the terminal lives on, so keep its router entry.
  const auto serverIsHalted = [this]() {
    lock_guard<std::mutex> guard(terminalThreadMutex);
    return halt;
  };
  if (serverIsHalted()) {
    return;
  }
  if (!userInfo) {
    removeClient(id);
    return;
  }
  const int terminalFd = userInfo->fd();
  bool currentRegistration =
      terminalRouter->isCurrentRegistration(id, terminalFd);
  if (terminalEof) {
    // A live etterminal re-registers right away when only its pipe died.
    const auto replacementDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (currentRegistration &&
           std::chrono::steady_clock::now() < replacementDeadline) {
      if (serverIsHalted() || serverClientState->isShuttingDown()) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      currentRegistration =
          terminalRouter->isCurrentRegistration(id, terminalFd);
    }
  }
  if (serverIsHalted()) {
    return;
  }
  if (!currentRegistration) {
    // Superseded pipe: keep the new registration and key, and drop the
    // client connection so it reconnects to a pump for the new fd.
    destroyPartialConnection(id);
  } else if (terminalRouter->removeTerminal(id, terminalFd)) {
    removeClient(id);
  } else {
    destroyPartialConnection(id);
  }
}
}  // namespace et
