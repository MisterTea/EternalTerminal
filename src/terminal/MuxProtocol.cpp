#include "MuxProtocol.hpp"

#include <sys/stat.h>

#include "ClientArgParsing.hpp"
#include "TimeParser.hpp"

#ifndef WIN32
#include <sys/socket.h>
#include <sys/un.h>
#endif

namespace et {
namespace {

uint32_t peekU32(const unsigned char* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void pokeU32(unsigned char* p, uint32_t value) {
  p[0] = static_cast<unsigned char>((value >> 24) & 0xff);
  p[1] = static_cast<unsigned char>((value >> 16) & 0xff);
  p[2] = static_cast<unsigned char>((value >> 8) & 0xff);
  p[3] = static_cast<unsigned char>(value & 0xff);
}

string toLower(string s) {
  for (char& c : s) {
    c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

}  // namespace

void MuxBuffer::clear() {
  buf.clear();
  offset = 0;
}

void MuxBuffer::putU32(uint32_t value) {
  unsigned char raw[4];
  pokeU32(raw, value);
  buf.append(reinterpret_cast<char*>(raw), 4);
}

void MuxBuffer::putBool(bool value) { putU32(value ? 1 : 0); }

void MuxBuffer::putString(const string& value) {
  putU32(static_cast<uint32_t>(value.size()));
  buf.append(value);
}

void MuxBuffer::putBytes(const void* data, size_t len) {
  buf.append(reinterpret_cast<const char*>(data), len);
}

bool MuxBuffer::getU32(uint32_t* value) {
  if (remaining() < 4) {
    return false;
  }
  *value = peekU32(reinterpret_cast<const unsigned char*>(buf.data() + offset));
  offset += 4;
  return true;
}

bool MuxBuffer::getBool(bool* value) {
  uint32_t raw = 0;
  if (!getU32(&raw)) {
    return false;
  }
  *value = raw != 0;
  return true;
}

bool MuxBuffer::getString(string* value) {
  uint32_t len = 0;
  if (!getU32(&len)) {
    return false;
  }
  if (remaining() < len) {
    return false;
  }
  value->assign(buf.data() + offset, len);
  offset += len;
  return true;
}

bool muxWriteAll(int fd, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = ::write(fd, data + sent, len - sent);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

int muxPollFd(int fd, short events, int timeoutMs) {
#ifdef WIN32
  WSAPOLLFD pfd{};
  pfd.fd = static_cast<SOCKET>(fd);
  if (events & POLLIN) {
    pfd.events = static_cast<short>(pfd.events | POLLRDNORM);
  }
  if (events & POLLOUT) {
    pfd.events = static_cast<short>(pfd.events | POLLWRNORM);
  }
  return ::WSAPoll(&pfd, 1, timeoutMs);
#else
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = events;
  return ::poll(&pfd, 1, timeoutMs);
#endif
}

bool muxReadExact(int fd, char* data, size_t len, int timeoutMs) {
  size_t got = 0;
  while (got < len) {
    if (timeoutMs >= 0) {
      int rc = muxPollFd(fd, POLLIN, timeoutMs);
      if (rc == 0) {
        errno = ETIMEDOUT;
        return false;
      }
      if (rc < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
    }
    ssize_t n = ::read(fd, data + got, len - got);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EPIPE;
      return false;
    }
    got += static_cast<size_t>(n);
  }
  return true;
}

MuxConnection::MuxConnection(int fd, bool takeOwnership)
    : sockFd(fd), ownsFd(takeOwnership) {}

MuxConnection::~MuxConnection() { close(); }

int MuxConnection::release() {
  ownsFd = false;
  int fd = sockFd;
  sockFd = -1;
  return fd;
}

void MuxConnection::close() {
  if (ownsFd && sockFd >= 0) {
    ::close(sockFd);
  }
  sockFd = -1;
  ownsFd = false;
}

bool MuxConnection::writePacket(const MuxBuffer& body) {
  MuxBuffer framed;
  framed.putString(body.data());
  return muxWriteAll(sockFd, framed.data().data(), framed.size());
}

bool MuxConnection::readPacket(MuxBuffer* body, int timeoutMs) {
  char lenBuf[4];
  if (!muxReadExact(sockFd, lenBuf, 4, timeoutMs)) {
    return false;
  }
  uint32_t len = peekU32(reinterpret_cast<const unsigned char*>(lenBuf));
  if (len > 256 * 1024) {
    errno = EMSGSIZE;
    return false;
  }
  string payload(len, '\0');
  if (len > 0 &&
      !muxReadExact(sockFd, &payload[0], len, timeoutMs < 0 ? -1 : timeoutMs)) {
    return false;
  }
  body->assign(std::move(payload));
  return true;
}

bool MuxConnection::sendFd(int fdToSend) {
#ifdef WIN32
  (void)fdToSend;
  errno = ENOTSUP;
  return false;
#else
  char dummy = '\0';
  iovec iov{};
  iov.iov_base = &dummy;
  iov.iov_len = 1;

  char cmsgBuf[CMSG_SPACE(sizeof(int))];
  memset(cmsgBuf, 0, sizeof(cmsgBuf));
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cmsgBuf;
  msg.msg_controllen = sizeof(cmsgBuf);

  cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &fdToSend, sizeof(int));

  while (true) {
    ssize_t n = ::sendmsg(sockFd, &msg, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    return n == 1;
  }
#endif
}

bool MuxConnection::recvFd(int* outFd) {
#ifdef WIN32
  (void)outFd;
  errno = ENOTSUP;
  return false;
#else
  char dummy = '\0';
  iovec iov{};
  iov.iov_base = &dummy;
  iov.iov_len = 1;

  char cmsgBuf[CMSG_SPACE(sizeof(int))];
  memset(cmsgBuf, 0, sizeof(cmsgBuf));
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cmsgBuf;
  msg.msg_controllen = sizeof(cmsgBuf);

  auto deadline = chrono::steady_clock::now() + chrono::seconds(5);
  while (true) {
    ssize_t n = ::recvmsg(sockFd, &msg, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        if (chrono::steady_clock::now() >= deadline) {
          return false;
        }
        pollfd pfd{};
        pfd.fd = sockFd;
        pfd.events = POLLIN;
        ::poll(&pfd, 1, 100);
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EPIPE;
      return false;
    }
    break;
  }

  for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
       cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
      memcpy(outFd, CMSG_DATA(cmsg), sizeof(int));
      return true;
    }
  }
  errno = EINVAL;
  return false;
#endif
}

ControlMasterMode parseControlMasterValue(const string& value) {
  string v = toLower(value);
  if (v == "yes" || v == "true") {
    return ControlMasterMode::Yes;
  }
  if (v == "auto") {
    return ControlMasterMode::Auto;
  }
  if (v == "no" || v == "false") {
    return ControlMasterMode::No;
  }
  throw runtime_error("Invalid ControlMaster value: " + value);
}

ControlPersistConfig parseControlPersistValue(const string& value) {
  ControlPersistConfig cfg;
  string v = toLower(value);
  if (v == "no" || v == "false") {
    cfg.enabled = false;
    cfg.seconds = 0;
    return cfg;
  }
  if (v == "yes" || v == "true") {
    cfg.enabled = true;
    cfg.seconds = 0;  // forever
    return cfg;
  }
  long seconds = parseTimeString(value, -1);
  if (seconds < 0 || seconds > std::numeric_limits<int>::max()) {
    throw runtime_error("Invalid ControlPersist value: " + value);
  }
  cfg.enabled = true;
  cfg.seconds = static_cast<int>(seconds);
  return cfg;
}

bool controlPathSocketExists(const string& path) {
  if (path.empty()) {
    return false;
  }
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    return false;
  }
#ifdef S_IFSOCK
  return S_ISSOCK(st.st_mode);
#else
  return true;
#endif
}

string expandControlPath(const string& path) {
  // Token expansion (%h, %C, ...) is out of scope for this branch; accept the
  // path literally so Cursor-style absolute ControlPath values work.
  return path;
}

namespace {

bool isPortToken(const string& value) {
  if (value.empty()) {
    return false;
  }
  char* end = nullptr;
  long port = strtol(value.c_str(), &end, 10);
  return end != value.c_str() && end != nullptr && *end == '\0' && port >= 1 &&
         port <= 65535;
}

void recordSessionOption(MuxParseResult* result, const string& option) {
  auto eq = option.find('=');
  string key = eq == string::npos ? option : option.substr(0, eq);
  string value = eq == string::npos ? "yes" : option.substr(eq + 1);
  string keyLower = toLower(key);
  if (keyLower == "controlmaster") {
    result->options.controlMaster = parseControlMasterValue(value);
  } else if (keyLower == "controlpath") {
    result->options.controlPath = expandControlPath(value);
  } else if (keyLower == "controlpersist") {
    result->options.controlPersist = parseControlPersistValue(value);
  } else {
    result->options.passthroughOptions.push_back(option);
  }
  // cxxopts still has to see -o. -G and session options read it from the
  // remaining argv; mux only records the Control* subset above.
  result->remainingArgs.push_back("-o");
  result->remainingArgs.push_back(option);
}

// OpenSSH: a value-taking short consumes the rest of a cluster, or the next
// argv token when the cluster ends on that letter.
string takeShortValue(const vector<string>& args, size_t* argIndex,
                      const string& cluster, size_t* charIndex, char flag) {
  if (*charIndex + 1 < cluster.size()) {
    string value = cluster.substr(*charIndex + 1);
    *charIndex = cluster.size();
    return value;
  }
  if (*argIndex + 1 >= args.size()) {
    throw runtime_error(string("-") + flag + " requires an argument");
  }
  *charIndex += 1;
  return args[++(*argIndex)];
}

void parseShortCluster(MuxParseResult* result, const vector<string>& args,
                       size_t* argIndex) {
  const string& arg = args[*argIndex];
  const string cluster = arg.substr(1);
  size_t k = 0;
  while (k < cluster.size()) {
    const char flag = cluster[k];
    switch (flag) {
      case 'p': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (!isPortToken(value)) {
          throw runtime_error("Invalid sshd port: " + value);
        }
        result->ssh.sshPortSet = true;
        result->ssh.sshPort = std::stoi(value);
        break;
      }
      case 'l': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-l requires a username");
        }
        result->ssh.loginNameSet = true;
        result->ssh.loginName = value;
        break;
      }
      case 'c': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-c requires a cipher spec");
        }
        result->ssh.cipherSet = true;
        result->ssh.cipher = value;
        break;
      }
      case 'e': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-e requires an escape character");
        }
        result->ssh.escapeSet = true;
        result->ssh.escapeChar = value;
        break;
      }
      case 'L': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-L requires a forward specification");
        }
        result->ssh.localForwards.push_back(value);
        break;
      }
      case 'R': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-R requires a forward specification");
        }
        result->ssh.remoteForwards.push_back(value);
        break;
      }
      case 'i': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-i requires an identity file");
        }
        result->ssh.identityFiles.push_back(value);
        break;
      }
      case 'J': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        if (value.empty()) {
          throw runtime_error("-J requires a jump host");
        }
        result->ssh.jumpHostSet = true;
        result->ssh.jumpHost = value;
        result->ssh.jumpHostArgIndex = static_cast<int>(*argIndex);
        break;
      }
      case 't':
        result->ssh.pty = PtyOverride::Force;
        ++k;
        break;
      case 'T':
        result->ssh.pty = PtyOverride::Disable;
        result->remainingArgs.push_back("-T");
        ++k;
        break;
      case 'X':
      case 'Y':
      case 'x':
        result->ssh.disableX11 = flag == 'x';
        result->ssh.forwardX11 = flag != 'x';
        result->ssh.trustX11 = flag == 'Y';
        ++k;
        break;
      case 'f':
        result->ssh.background = true;
        ++k;
        break;
      case 'N':
        result->ssh.noRemoteCommand = true;
        ++k;
        break;
      case 'v':
        result->ssh.verboseCount++;
        ++k;
        break;
      case 'M':
        result->options.controlMaster = ControlMasterMode::Yes;
        ++k;
        break;
      case 'S': {
        string path = takeShortValue(args, argIndex, cluster, &k, flag);
        result->options.controlPath = expandControlPath(path);
        break;
      }
      case 'O': {
        string cmd = takeShortValue(args, argIndex, cluster, &k, flag);
        result->options.ctlCommand = toLower(cmd);
        break;
      }
      case 'o': {
        string option = takeShortValue(args, argIndex, cluster, &k, flag);
        recordSessionOption(result, option);
        break;
      }
      case 'D':
      case 'W':
      case 'F':
      case 'r':
      case 'u':
      case 'k': {
        string value = takeShortValue(args, argIndex, cluster, &k, flag);
        result->remainingArgs.push_back(string("-") + flag);
        result->remainingArgs.push_back(value);
        break;
      }
      case 'G':
      case 'V':
      case 'h':
        result->remainingArgs.push_back(string("-") + flag);
        ++k;
        break;
      case 'B':
      case 'b':
      case 'E':
      case 'I':
      case 'm':
      case 'P':
      case 'Q':
      case 'w':
        // Unsupported OpenSSH options that take a value. Drop the value too
        // so it is not taken as the host.
        takeShortValue(args, argIndex, cluster, &k, flag);
        break;
      default:
        // Other letters take no value. cxxopts' allow_unrecognised_options
        // tolerates them one at a time.
        result->remainingArgs.push_back(string("-") + flag);
        ++k;
        break;
    }
  }
}

}  // namespace

MuxParseResult parseMuxCliOptions(int argc, char** argv) {
  MuxParseResult result;
  result.remainingArgs.reserve(static_cast<size_t>(argc));
  if (argc > 0) {
    result.remainingArgs.push_back(argv[0]);
  }

  vector<string> args;
  for (int i = 1; i < argc; i++) {
    args.push_back(argv[i]);
  }

  for (size_t i = 0; i < args.size();) {
    const string& arg = args[i];
    if (arg == "--") {
      // Host follows, even when it looks like a flag. Do not parse the
      // remote command.
      for (; i < args.size(); ++i) {
        result.remainingArgs.push_back(args[i]);
      }
      break;
    }
    if (arg.size() >= 2 && arg[0] == '-' && arg != "-") {
      if (arg[1] == '-') {
        if (arg == "--jumphost" || arg.rfind("--jumphost=", 0) == 0) {
          result.ssh.explicitJumpHostIndex = static_cast<int>(i);
        } else if (arg == "--no-pty") {
          result.ssh.pty = PtyOverride::Disable;
        }
        result.remainingArgs.push_back(arg);
        if (arg.find('=') == string::npos && etOptionConsumesValue(arg) &&
            i + 1 < args.size()) {
          result.remainingArgs.push_back(args[++i]);
        }
        ++i;
        continue;
      }
      parseShortCluster(&result, args, &i);
      ++i;
      continue;
    }
    // First positional is the destination. Flags after it belong to the
    // remote command.
    for (; i < args.size(); ++i) {
      result.remainingArgs.push_back(args[i]);
    }
    break;
  }

  return result;
}

}  // namespace et
