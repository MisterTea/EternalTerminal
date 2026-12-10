#include "PortForwardHandler.hpp"

#include <cstdint>

#include "PipeSocketHandler.hpp"
#include "SshAgentSessionBind.hpp"
#include "TcpSocketHandler.hpp"
#include "TerminalSocket.hpp"

namespace et {
namespace {

#ifdef WIN32
bool pathsEqual(const string& a, const string& b) {
  string na = a, nb = b;
  for (char& c : na) {
    if (c == '\\') c = '/';
  }
  for (char& c : nb) {
    if (c == '\\') c = '/';
  }
  return na == nb;
}
#else
inline bool pathsEqual(const string& a, const string& b) { return a == b; }
#endif

bool endpointsEqual(const SocketEndpoint& a, const SocketEndpoint& b) {
  if (a.has_port() != b.has_port()) {
    return false;
  }
  if (a.has_port() && a.port() != b.port()) {
    return false;
  }
  string aName = a.has_name() ? a.name() : "";
  string bName = b.has_name() ? b.name() : "";
  return pathsEqual(aName, bName);
}

bool sourceRequestsEqual(const PortForwardSourceRequest& a,
                         const SocketEndpoint& source,
                         const SocketEndpoint& destination) {
  if (!a.has_source() || !a.has_destination()) {
    return false;
  }
  return endpointsEqual(a.source(), source) &&
         endpointsEqual(a.destination(), destination);
}

}  // namespace

PortForwardHandler::PortForwardHandler(
    shared_ptr<SocketHandler> _networkSocketHandler,
    shared_ptr<SocketHandler> _pipeSocketHandler, uid_t userid, gid_t groupid)
    : networkSocketHandler(_networkSocketHandler),
      pipeSocketHandler(_pipeSocketHandler),
      sessionUid(userid),
      sessionGid(groupid) {}

PortForwardHandler::~PortForwardHandler() {
  lock_guard<recursive_mutex> guard(handlerMutex);
  socketIdSourceHandlerMap.clear();
  sourceHandlers.clear();
  for (const auto& directory : temporaryDirectories) {
    try {
      fs::remove(directory);
    } catch (const fs::filesystem_error& ex) {
      LOG(WARNING) << "Could not remove forwarding directory: " << ex.what();
    }
  }
}

void PortForwardHandler::prunePendingDestinations() {
  for (auto it = pendingDestinations.begin();
       it != pendingDestinations.end();) {
    const auto handler = it->second.handler.lock();
    if (!handler || !handler->hasUnassignedFd(it->second.fd)) {
      it = pendingDestinations.erase(it);
    } else {
      ++it;
    }
  }
}

void PortForwardHandler::update(vector<PortForwardDestinationRequest>* requests,
                                vector<PortForwardData>* dataToSend,
                                const set<int>* readyFds, bool peerConnected) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  vector<int> closedSourceSocketIds;
  for (auto& it : sourceHandlers) {
    if (it->update(dataToSend, readyFds, &closedSourceSocketIds)) {
      ++forwardFdsGeneration;
    }
  }
  for (int socketId : closedSourceSocketIds) {
    socketIdSourceHandlerMap.erase(socketId);
  }
  // Prune after expiry and before accepts can recycle an expired fd.
  prunePendingDestinations();
  for (auto& it : sourceHandlers) {
    SocketEndpoint destination;
    int fd = it->listen(&destination, readyFds);
    if (fd >= 0) {
      const int requestId = nextDestinationRequest;
      nextDestinationRequest = requestId == INT32_MAX ? 1 : requestId + 1;
      pendingDestinations[requestId] = PendingDestination{it, fd, destination};
      unsentDestinationRequests.push_back(requestId);
    }
  }
  // Request only connections that are still pending. One that expired while
  // the peer was away is closed without ever reaching the recovery buffer.
  for (auto it = unsentDestinationRequests.begin();
       it != unsentDestinationRequests.end();) {
    auto pending = pendingDestinations.find(*it);
    if (pending == pendingDestinations.end()) {
      LOG(INFO) << "Dropping destination request " << *it
                << ": its connection closed before the peer was reachable";
      it = unsentDestinationRequests.erase(it);
    } else if (peerConnected) {
      PortForwardDestinationRequest pfr;
      *(pfr.mutable_destination()) = pending->second.destination;
      pfr.set_fd(*it);
      requests->push_back(pfr);
      it = unsentDestinationRequests.erase(it);
    } else {
      ++it;
    }
  }

  for (auto& it : destinationHandlers) {
    it.second->update(dataToSend, readyFds);
    if (it.second->getFd() == -1) {
      // Kill the handler and don't update the rest: we'll pick
      // them up later
      destinationHandlers.erase(it.first);
      ++forwardFdsGeneration;
      break;
    }
  }
}

PortForwardSourceResponse PortForwardHandler::createSource(
    const PortForwardSourceRequest& pfsr, string* sourceName, uid_t userid,
    gid_t groupid) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  try {
    if (pfsr.has_source() && sourceName) {
      throw runtime_error(
          "Do not set a source when forwarding named pipes with environment "
          "variables");
    }
    SocketEndpoint source;
    if (pfsr.has_source()) {
      source = pfsr.source();
    } else {
      // The request comes from the client: a tunnel with neither a source
      // nor an environment variable is malformed, so reject it rather than
      // aborting the shared daemon.
      if (sourceName == nullptr) {
        throw runtime_error(
            "A forward needs a source or an environment variable");
      }
      // Make a random file to forward the pipe
      string sourcePattern =
          GetTempDirectory() + string("et_forward_sock_XXXXXX");
#ifndef WIN32
      if (::mkdtemp(&sourcePattern[0]) == nullptr) {
        throw runtime_error(string("Cannot create a forwarding directory: ") +
                            strerror(errno));
      }
      string sourceDirectory = sourcePattern;
      temporaryDirectories.push_back(sourceDirectory);
      if (::chmod(sourceDirectory.c_str(), S_IRUSR | S_IWUSR | S_IXUSR) != 0 ||
          ::chown(sourceDirectory.c_str(), userid, groupid) != 0) {
        throw runtime_error(
            string("Cannot prepare the forwarding directory: ") +
            strerror(errno));
      }
#else
      string sourceDirectory = mktemp(&sourcePattern[0]);
      FATAL_FAIL(mkdir(&sourceDirectory[0]));
      temporaryDirectories.push_back(sourceDirectory);
#endif
      string sourcePath = string(sourceDirectory) + "/sock";

      source.set_name(sourcePath);
      *sourceName = sourcePath;
      LOG(INFO) << "Creating pipe at " << sourcePath;
    }
    if (source.has_port()) {
      if (sourceName != nullptr) {
        STFATAL << "Tried to create a port forward but with a place to put "
                   "the name!";
      }
      auto handler = shared_ptr<ForwardSourceHandler>(new ForwardSourceHandler(
          networkSocketHandler, source, pfsr.destination()));
      sourceHandlers.push_back(handler);
      ++forwardFdsGeneration;
      return PortForwardSourceResponse();
    } else {
      // Perform unlink/bind/listen as the session user so a client-chosen path
      // cannot delete or chown root-owned files.
      auto concretePipe =
          dynamic_pointer_cast<PipeSocketHandler>(pipeSocketHandler);
      if (concretePipe && userid != static_cast<uid_t>(-1) &&
          groupid != static_cast<gid_t>(-1)) {
        concretePipe->listenAsUser(source, userid, groupid);
        auto handler =
            shared_ptr<ForwardSourceHandler>(new ForwardSourceHandler(
                pipeSocketHandler, source, pfsr.destination(), true));
        sourceHandlers.push_back(handler);
        ++forwardFdsGeneration;
        return PortForwardSourceResponse();
      }
      auto handler = shared_ptr<ForwardSourceHandler>(new ForwardSourceHandler(
          pipeSocketHandler, source, pfsr.destination()));
      sourceHandlers.push_back(handler);
      ++forwardFdsGeneration;
      return PortForwardSourceResponse();
    }
  } catch (const std::runtime_error& ex) {
    PortForwardSourceResponse pfsr;
    pfsr.set_error(ex.what());
    return pfsr;
  }
}

bool PortForwardHandler::removeSource(const PortForwardSourceRequest& pfsr) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  for (auto it = sourceHandlers.begin(); it != sourceHandlers.end(); ++it) {
    if (!sourceRequestsEqual(pfsr, (*it)->getSource(),
                             (*it)->getDestination())) {
      continue;
    }
    // Drop socket-id mappings that pointed at this source.
    for (auto mapIt = socketIdSourceHandlerMap.begin();
         mapIt != socketIdSourceHandlerMap.end();) {
      if (mapIt->second == *it) {
        mapIt = socketIdSourceHandlerMap.erase(mapIt);
      } else {
        ++mapIt;
      }
    }
    sourceHandlers.erase(it);
    ++forwardFdsGeneration;
    return true;
  }
  return false;
}

PortForwardSourceResponse PortForwardHandler::createSocksSource(
    const SocketEndpoint& source) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  try {
    SocketEndpoint unusedDestination;
    auto handler = shared_ptr<ForwardSourceHandler>(new ForwardSourceHandler(
        networkSocketHandler, source, unusedDestination, false, true));
    sourceHandlers.push_back(handler);
    ++forwardFdsGeneration;
    return PortForwardSourceResponse();
  } catch (const std::runtime_error& ex) {
    PortForwardSourceResponse response;
    response.set_error(ex.what());
    return response;
  }
}

PortForwardSourceResponse PortForwardHandler::createStdioForward(
    const SocketEndpoint& destination, int readFd, int writeFd, bool closeFds) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  try {
    auto handler = shared_ptr<ForwardSourceHandler>(new ForwardSourceHandler(
        networkSocketHandler, destination, readFd, writeFd, closeFds));
    sourceHandlers.push_back(handler);
    ++forwardFdsGeneration;
    return PortForwardSourceResponse();
  } catch (const std::runtime_error& ex) {
    PortForwardSourceResponse response;
    response.set_error(ex.what());
    return response;
  }
}

void PortForwardHandler::setSshAgentSessionBinds(const string& agentSocketPath,
                                                 const vector<string>& binds) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  sshAgentSocketPath = agentSocketPath;
  sshAgentSessionBinds = binds;
}

int PortForwardHandler::createX11Source(const string& name) {
#ifdef WIN32
  throw runtime_error("X11 forwarding is unavailable on Windows servers");
#else
  lock_guard<recursive_mutex> guard(handlerMutex);
  // A separate handler allows multiple sessions to bind port zero.
  auto listener = make_shared<TcpSocketHandler>();
  SocketEndpoint source;
  source.set_name("127.0.0.1");
  source.set_port(0);
  SocketEndpoint destination;
  destination.set_name(name);
  auto forward =
      make_shared<ForwardSourceHandler>(listener, source, destination);
  const auto fds = listener->getEndpointFds(source);
  sockaddr_in address{};
  socklen_t length = sizeof(address);
  if (fds.size() != 1 ||
      getsockname(*fds.begin(), reinterpret_cast<sockaddr*>(&address),
                  &length) != 0 ||
      ntohs(address.sin_port) < 6000) {
    throw runtime_error("Could not allocate a loopback X11 display");
  }
  sourceHandlers.push_back(forward);
  ++forwardFdsGeneration;
  return ntohs(address.sin_port) - 6000;
#endif
}

PortForwardDestinationResponse PortForwardHandler::createDestination(
    const PortForwardDestinationRequest& pfdr) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  const X11Forward* x11 = nullptr;
  if (!pfdr.destination().has_port() &&
      pfdr.destination().name().starts_with(X11ForwardPrefix)) {
    if (!x11Forward || pfdr.destination().name() != x11Forward->destination ||
        std::chrono::steady_clock::now() >= x11Forward->expires) {
      PortForwardDestinationResponse response;
      response.set_clientfd(pfdr.fd());
      response.set_error("X11 forwarding is unavailable for this connection");
      return response;
    }
    x11 = &*x11Forward;
  }
  const auto& destination = x11 ? x11->endpoint : pfdr.destination();
  int fd = -1;
  if (destination.has_port()) {
    if (destination.has_name() && !destination.name().empty()) {
      fd = networkSocketHandler->connect(destination);
    } else {
      // Try ipv6 first
      SocketEndpoint ipv6Localhost;
      ipv6Localhost.set_name("::1");
      ipv6Localhost.set_port(destination.port());

      fd = networkSocketHandler->connect(ipv6Localhost);
      if (fd == -1) {
        SocketEndpoint ipv4Localhost;
        ipv4Localhost.set_name("127.0.0.1");
        ipv4Localhost.set_port(destination.port());
        // Try ipv4 next
        fd = networkSocketHandler->connect(ipv4Localhost);
      }
    }
  } else {
    // Connect as the session user so root etserver cannot open privileged
    // sockets (e.g. docker.sock) on behalf of an unprivileged client.
    auto concretePipe =
        dynamic_pointer_cast<PipeSocketHandler>(pipeSocketHandler);
    if (concretePipe && sessionUid != static_cast<uid_t>(-1) &&
        sessionGid != static_cast<gid_t>(-1)) {
      fd = concretePipe->connectAsUser(destination, sessionUid, sessionGid);
    } else {
      fd = pipeSocketHandler->connect(destination);
    }
  }
  return finishDestination(pfdr, fd, fd < 0 ? GetErrno() : 0);
}

PortForwardDestinationResponse PortForwardHandler::finishDestination(
    const PortForwardDestinationRequest& pfdr, int fd, int error) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  const X11Forward* x11 = nullptr;
  if (!pfdr.destination().has_port() &&
      pfdr.destination().name().starts_with(X11ForwardPrefix) && x11Forward &&
      pfdr.destination().name() == x11Forward->destination) {
    x11 = &*x11Forward;
  }
  const auto& destination = x11 ? x11->endpoint : pfdr.destination();
  const bool isTcp = destination.has_port();
  PortForwardDestinationResponse pfdresponse;
  pfdresponse.set_clientfd(pfdr.fd());
  bool bindAgent = !x11 && !isTcp && !sshAgentSessionBinds.empty() &&
                   pathsEqual(destination.name(), sshAgentSocketPath);
  if (fd == -1) {
    pfdresponse.set_error(strerror(error));
  } else if (bindAgent &&
             !sendAgentSessionBinds(pipeSocketHandler.get(), fd,
                                    sshAgentSocketPath, sshAgentSessionBinds)) {
    pipeSocketHandler->close(fd);
    pfdresponse.set_error("could not send ssh agent session binding");
  } else {
    int socketId = rand();
    int attempts = 0;
    while (destinationHandlers.find(socketId) != destinationHandlers.end()) {
      socketId = rand();
      attempts++;
      if (attempts >= 100000) {
        pfdresponse.set_error("Could not find empty socket id");
        break;
      }
    }
    if (!pfdresponse.has_error()) {
      LOG(INFO) << "Created socket/fd pair: " << socketId << ' ' << fd;
      destinationHandlers[socketId] = make_unique<ForwardDestinationHandler>(
          isTcp ? networkSocketHandler : pipeSocketHandler, fd, socketId,
          bindAgent ? make_unique<AgentSessionBindReplies>(
                          sshAgentSessionBinds.size(), sshAgentSocketPath)
                    : nullptr,
          x11);
      pfdresponse.set_socketid(socketId);
      ++forwardFdsGeneration;
    }
  }
  return pfdresponse;
}

void PortForwardHandler::handlePacket(const Packet& packet,
                                      shared_ptr<Connection> connection,
                                      TerminalSocketRequests* terminalSockets) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  switch (TerminalPacketType(packet.getHeader())) {
    case TerminalPacketType::PORT_FORWARD_DATA: {
      PortForwardData pwd = stringToProto<PortForwardData>(packet.getPayload());
      if (pwd.sourcetodestination()) {
        VLOG(1) << "Got data for destination socket: " << pwd.socketid();
        auto it = destinationHandlers.find(pwd.socketid());
        if (it == destinationHandlers.end()) {
          LOG(WARNING) << "Got data for a socket id that has already closed: "
                       << pwd.socketid();
        } else if (pwd.half_close()) {
          LOG(INFO) << "Port forward socket write-shutdown: " << pwd.socketid();
          it->second->shutdownWrite();
        } else if (pwd.has_closed() || pwd.has_error()) {
          LOG(INFO) << "Port forward socket "
                    << (pwd.has_closed() ? "closed: " : "errored: ")
                    << pwd.socketid();
          destinationHandlers.erase(it);
          ++forwardFdsGeneration;
        } else {
          it->second->write(pwd.buffer());
          if (it->second->rejectedX11Setup()) {
            PortForwardData closed;
            closed.set_socketid(pwd.socketid());
            closed.set_sourcetodestination(false);
            closed.set_closed(true);
            destinationHandlers.erase(it);
            ++forwardFdsGeneration;
            connection->writePacket(Packet(
                TerminalPacketType::PORT_FORWARD_DATA, protoToString(closed)));
          }
        }
      } else if (pwd.has_closed() || pwd.has_error()) {
        LOG(INFO) << "Port forward socket "
                  << (pwd.has_closed() ? "closed: " : "errored: ")
                  << pwd.socketid();
        closeSourceSocketId(pwd.socketid());
      } else {
        VLOG(1) << "Got data for source socket: " << pwd.socketid();
        sendDataToSourceOnSocket(pwd.socketid(), pwd.buffer());
      }
      break;
    }
    case TerminalPacketType::PORT_FORWARD_DESTINATION_REQUEST: {
      PortForwardDestinationRequest pfdr =
          stringToProto<PortForwardDestinationRequest>(packet.getPayload());
      LOG(INFO) << "Got new port destination request for "
                << pfdr.destination();
      if (terminalSockets && terminalSockets->tryHandle(pfdr)) break;
      PortForwardDestinationResponse pfdresponse = createDestination(pfdr);
      Packet sendPacket(
          uint8_t(TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE),
          protoToString(pfdresponse));
      connection->writePacket(sendPacket);
      break;
    }
    case TerminalPacketType::PORT_FORWARD_DESTINATION_RESPONSE: {
      PortForwardDestinationResponse pfdr =
          stringToProto<PortForwardDestinationResponse>(packet.getPayload());
      const auto pending = pendingDestinations.find(pfdr.clientfd());
      const auto sourceHandler = pending == pendingDestinations.end()
                                     ? nullptr
                                     : pending->second.handler.lock();
      const int sourceFd =
          pending == pendingDestinations.end() ? -1 : pending->second.fd;
      if (pending != pendingDestinations.end()) {
        pendingDestinations.erase(pending);
      }
      if (!sourceHandler || !sourceHandler->hasUnassignedFd(sourceFd)) {
        // The source expired or was removed. Close any destination the peer
        // opened rather than attach it to a reused fd.
        LOG(INFO) << "Ignoring stale destination response " << pfdr.clientfd();
        if (!pfdr.has_error() && pfdr.has_socketid() && connection) {
          PortForwardData closed;
          closed.set_socketid(pfdr.socketid());
          closed.set_sourcetodestination(true);
          closed.set_closed(true);
          connection->writePacket(Packet(TerminalPacketType::PORT_FORWARD_DATA,
                                         protoToString(closed)));
        }
        break;
      }
      if (pfdr.has_error()) {
        LOG(INFO) << "Could not connect to server through tunnel: "
                  << pfdr.error();
        for (auto& handler : sourceHandlers) {
          handler->finishSocksConnect(sourceFd, false);
        }
        closeSourceFd(sourceFd);
      } else {
        LOG(INFO) << "Received socket/fd map from server: " << pfdr.socketid()
                  << " " << pfdr.clientfd();
        addSourceSocketId(pfdr.socketid(), sourceFd);
        for (auto& handler : sourceHandlers) {
          handler->finishSocksConnect(sourceFd, true);
        }
      }
      break;
    }
    default: {
      STFATAL << "Unknown packet type: " << int(packet.getHeader());
    }
  }
}

void PortForwardHandler::closeSourceFd(int fd) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  for (auto& it : sourceHandlers) {
    if (it->hasUnassignedFd(fd)) {
      it->closeUnassignedFd(fd);
      return;
    }
  }
  STERROR << "Tried to close an unassigned socket that didn't exist (maybe "
             "it was already removed?): "
          << fd;
}

void PortForwardHandler::addSourceSocketId(int socketId, int sourceFd) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  for (auto& it : sourceHandlers) {
    if (it->hasUnassignedFd(sourceFd)) {
      it->addSocket(socketId, sourceFd);
      socketIdSourceHandlerMap[socketId] = it;
      ++forwardFdsGeneration;
      return;
    }
  }
  STERROR << "Tried to add a socketId but the corresponding sourceFd is "
             "already dead: "
          << socketId << " " << sourceFd;
}

void PortForwardHandler::closeSourceSocketId(int socketId) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  auto it = socketIdSourceHandlerMap.find(socketId);
  if (it == socketIdSourceHandlerMap.end()) {
    STERROR << "Tried to close a socket id that doesn't exist";
    return;
  }
  it->second->closeSocket(socketId);
  socketIdSourceHandlerMap.erase(socketId);
  ++forwardFdsGeneration;
}

void PortForwardHandler::getForwardFds(set<int>* fds, uint64_t* generation) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  for (auto& handler : sourceHandlers) {
    handler->getActiveFds(fds);
  }
  for (auto& it : destinationHandlers) {
    int fd = it.second->getFd();
    if (fd >= 0) {
      fds->insert(fd);
    }
  }
  if (generation) {
    *generation = forwardFdsGeneration;
  }
}

uint64_t PortForwardHandler::getForwardFdsGeneration() const {
  lock_guard<recursive_mutex> guard(handlerMutex);
  return forwardFdsGeneration;
}

bool PortForwardHandler::hasActiveStdioForward() const {
  for (const auto& handler : sourceHandlers) {
    if (handler->stdioBridgeOpen()) {
      return true;
    }
  }
  return false;
}

void PortForwardHandler::sendDataToSourceOnSocket(int socketId,
                                                  const string& data) {
  lock_guard<recursive_mutex> guard(handlerMutex);
  auto it = socketIdSourceHandlerMap.find(socketId);
  if (it == socketIdSourceHandlerMap.end()) {
    STERROR << "Tried to send data on a socket id that doesn't exist: "
            << socketId;
    return;
  }
  it->second->sendDataOnSocket(socketId, data);
}
}  // namespace et
