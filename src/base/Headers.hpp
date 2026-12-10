#ifndef __ET_HEADERS__
#define __ET_HEADERS__

/**
 * @brief Central header that pulls in platform libraries, protobufs, and
 * utility helpers.
 *
 * Pulls in OS-specific headers, third-party dependencies, and defines
 * constants/macros that are shared by the Eternal Terminal binaries.
 */

#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT (1)
#endif
// httplib has to come before windows.h
#include "httplib.h"

#if __FreeBSD__
#define _WITH_GETLINE
#endif

#if __APPLE__
#include <sys/ucred.h>
#include <util.h>
#elif __FreeBSD__
#include <libutil.h>
#include <sys/socket.h>
#elif __NetBSD__  // do not need pty.h on NetBSD
#include <util.h>
#elif defined(_MSC_VER)
#include <WinSock2.h>
#include <Ws2tcpip.h>
#include <afunix.h>
#include <signal.h>

#include <codecvt>
inline int close(int fd) { return ::closesocket(fd); }
#else
#include <pty.h>
#include <signal.h>
#endif

#ifdef WIN32
using uid_t = int;
using gid_t = int;
#define SHUT_RD SD_RECEIVE
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
// Windows has no symlink-following open(); there is nothing to refuse.
#define O_NOFOLLOW 0
// Winsock never raises SIGPIPE.
#define MSG_NOSIGNAL 0
// Portable terminal-size payload used by UserTerminal implementations. Unix
// provides this through <sys/ioctl.h>; Windows consumers translate it to
// CONSOLE_SCREEN_BUFFER_INFO or ConPTY dimensions.
struct winsize {
  unsigned short ws_row;
  unsigned short ws_col;
  unsigned short ws_xpixel;
  unsigned short ws_ypixel;
};
#else
#include <arpa/inet.h>
#include <grp.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <paths.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <resolv.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <google/protobuf/message_lite.h>
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <ctime>
#include <deque>
#include <exception>
#include <fstream>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Need to check for Boost first because Mojave *has* std::filesystem,
// but won't let you use it.
#ifdef __APPLE__
#include <Availability.h>
#endif

#if defined(__APPLE__) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED < MAC_OS_X_VERSION_10_15
#if __has_include(<boost/filesystem.hpp>)
#include <boost/filesystem.hpp>
namespace fs = boost::filesystem;
#else
#include <filesystem>
namespace fs = std::filesystem;
#endif
#else
// For non-Apple systems, prefer std::filesystem
// Otherwise, older versions of boost cause failures.
#if __has_include(<filesystem>)
#include <filesystem>
namespace fs = std::filesystem;
#elif __has_include(<experimental/filesystem>)
#include <experimental/filesystem>
namespace fs = std::experimental::filesystem;
#elif __has_include(<boost/filesystem>)
#include <boost/filesystem>
namespace fs = boost::filesystem
#else
#pragma message "No filesystem library found."
#endif
#endif

#include "ET.pb.h"
#include "ETerminal.pb.h"
#include "ThreadPool.h"
#include "base64.h"
#include "easylogging++.h"
#include "sago/platform_folders.h"
#include "sole.hpp"

#if !defined(__ANDROID__)
#include "ust.hpp"
#endif

#ifdef WITH_UTEMPTER
#include "Utempter.hpp"
#endif

#if defined(_MSC_VER)
#define popen _popen
#define pclose _pclose

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

/* ssize_t is not defined on Windows */
#ifndef ssize_t
#if defined(_WIN64)
typedef signed __int64 ssize_t;
#else
typedef int ssize_t;
#endif
#endif /* !ssize_t */

/* On MSVC, ssize_t is SSIZE_T */
#ifdef _MSC_VER
#include <BaseTsd.h>
#define ssize_t SSIZE_T
#endif

inline struct tm* localtime_r(const time_t* timer, struct tm* result) {
  return localtime_s(result, timer) == 0 ? result : nullptr;
}

// Updates both the CRT table (getenv) and the Win32 block that CreateProcess
// children inherit.
inline int setenv(const char* name, const char* value, int overwrite) {
  if (!overwrite && getenv(name) != nullptr) {
    return 0;
  }
  if (_putenv_s(name, value) != 0) {
    return -1;
  }
  return SetEnvironmentVariableA(name, value) ? 0 : -1;
}
#endif

using namespace std;

// The ET protocol version supported by this binary. The legacy handshake path
// in ServerConnection and ClientConnection exists only for protocol-6 peers;
// remove it when this is next bumped.
static const int PROTOCOL_VERSION = 6;

// --kill rides in TERMINAL_INFO so older peers ignore it instead of aborting.
static const int SESSION_KILL_COMMAND_VERSION = 1;
const string SESSION_KILL_ACK = "ET_SESSION_KILLED_V1";

// Nonces for CryptoHandler
static const unsigned char CLIENT_SERVER_NONCE_MSB = 0;
static const unsigned char SERVER_CLIENT_NONCE_MSB = 1;

// system ssh config files
const string SYSTEM_SSH_CONFIG_PATH = "/etc/ssh/ssh_config";
const string USER_SSH_CONFIG_PATH = "/.ssh/config";

// Keepalive configs
const int MAX_CLIENT_KEEP_ALIVE_DURATION = 5;
// This should be at least double the value of MAX_CLIENT_KEEP_ALIVE_DURATION to
// allow enough time.
const int SERVER_KEEP_ALIVE_DURATION = 11;

// A client sends its initial payload immediately after the handshake. If it
// never arrives, no terminal was ever started, so the handler thread gives up
// rather than waiting for a client that is not coming back.
const int INITIAL_PAYLOAD_TIMEOUT_DURATION = 600;

#if defined(__ANDROID__)
#define STFATAL LOG(FATAL) << "No Stack Trace on Android" << endl

#define STERROR LOG(ERROR) << "No Stack Trace on Android" << endl
#else
#define STFATAL LOG(FATAL) << "Stack Trace: " << endl << ust::generate()

#define STERROR LOG(ERROR) << "Stack Trace: " << endl << ust::generate_raw()
#endif

/**
 * @brief Translates a socket error code (e.g. from WSAGetLastError() or
 * SO_ERROR) into the equivalent errno value. Identity on non-Windows.
 */
inline int TranslateSocketError(int retval) {
#ifdef WIN32
  if (retval >= 10000) {
    // Do some translation
    switch (retval) {
      case WSAEWOULDBLOCK:
        return EWOULDBLOCK;
      case WSAEADDRINUSE:
        return EADDRINUSE;
      case WSAEINPROGRESS:
        return EINPROGRESS;
      case WSAENOTSOCK:
        return ENOTSOCK;
      case WSAECONNRESET:
        return ECONNRESET;
      case WSAECONNABORTED:
        return ECONNABORTED;
      case WSAECONNREFUSED:
        return ECONNREFUSED;
      case WSAETIMEDOUT:
        return ETIMEDOUT;
      case WSAEINTR:
        return EINTR;
      case WSAEINVAL:
        return EINVAL;
      case WSAEACCES:
        return EACCES;
      case WSAEADDRNOTAVAIL:
        return EADDRNOTAVAIL;
      case WSAENETDOWN:
        return ENETDOWN;
      case WSAENETUNREACH:
        return ENETUNREACH;
      case WSAENETRESET:
        return ENETRESET;
      case WSAENOBUFS:
        return ENOBUFS;
      case WSAEMFILE:
        return EMFILE;
      case WSAEISCONN:
        return EISCONN;
      case WSAENOTCONN:
        return ENOTCONN;
      case WSAENAMETOOLONG:
        return ENAMETOOLONG;
      case WSAEAFNOSUPPORT:
        return EAFNOSUPPORT;
      case WSAEALREADY:
        return EALREADY;
      case WSAEDESTADDRREQ:
        return EDESTADDRREQ;
      case WSAEMSGSIZE:
        return EMSGSIZE;
      case WSAEPROTOTYPE:
        return EPROTOTYPE;
      case WSAENOPROTOOPT:
        return ENOPROTOOPT;
      case WSAEPROTONOSUPPORT:
        return EPROTONOSUPPORT;
      case WSAESOCKTNOSUPPORT:
        return ENOTSUP;
      case WSAEOPNOTSUPP:
        return EOPNOTSUPP;
      case WSAEPFNOSUPPORT:
        return EAFNOSUPPORT;
      case WSAEBADF:
        return EBADF;
      case WSAEFAULT:
        return EFAULT;
      case WSAELOOP:
        return ELOOP;
      case WSAEHOSTDOWN:
        return EHOSTUNREACH;
      case WSAEHOSTUNREACH:
        return EHOSTUNREACH;
      default:
        LOG(WARNING) << "Unmapped WSA error: " << retval;
        return retval;
    }
  }
#endif
  return retval;
}

/**
 * @brief Normalizes platform-specific errno values (translates Win32 WSA
 * errors).
 */
inline int GetErrno() {
#ifdef WIN32
  return TranslateSocketError(WSAGetLastError());
#else
  return errno;
#endif
}

inline void SetErrno(int e) {
#ifdef WIN32
  WSASetLastError(e);
#else
  errno = e;
#endif
}

#ifdef WIN32
inline string WindowsErrnoToString() {
  const int BUFSIZE = 4096;
  char buf[BUFSIZE];
  auto charsWritten = FormatMessageA(
      FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
      WSAGetLastError(), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf,
      BUFSIZE, NULL);
  if (charsWritten) {
    string s(buf, charsWritten + 1);
    return s;
  }
  return "Unknown Error";
}
#define FATAL_FAIL(X)                             \
  if (((X) == -1))                                \
    LOG(FATAL) << "Error: (" << WSAGetLastError() \
               << "): " << WindowsErrnoToString();

#define FATAL_FAIL_UNLESS_ZERO(X)                 \
  if (((X) != 0))                                 \
    LOG(FATAL) << "Error: (" << WSAGetLastError() \
               << "): " << WindowsErrnoToString();

#define FATAL_FAIL_UNLESS_EINVAL(X) FATAL_FAIL(X)

#else
#define FATAL_FAIL(X) \
  if (((X) == -1))    \
    STFATAL << "Error: (" << GetErrno() << "): " << strerror(GetErrno());

// On BSD/OSX we can get EINVAL if the remote side has closed the connection
// before we have initialized it.
#define FATAL_FAIL_UNLESS_EINVAL(X)        \
  if (((X) == -1) && GetErrno() != EINVAL) \
    STFATAL << "Error: (" << GetErrno() << "): " << strerror(GetErrno());

// On FreeBSD we can get EAGAIN on close if the descriptor is being
// selected.
#define FATAL_FAIL_UNLESS_EAGAIN(X)        \
  if (((X) == -1) && GetErrno() != EAGAIN) \
    STFATAL << "Error: (" << GetErrno() << "): " << strerror(GetErrno());
#endif

#ifndef ET_VERSION
#define ET_VERSION "unknown"
#endif

namespace et {
inline std::ostream& operator<<(std::ostream& os,
                                const et::SocketEndpoint& se) {
  if (se.has_name()) {
    os << se.name();
  }
  if (se.has_port()) {
    os << ":" << se.port();
  }
  return os;
}

template <typename Out>
inline void split(const std::string& s, char delim, Out result) {
  std::stringstream ss;
  ss.str(s);
  std::string item;
  while (std::getline(ss, item, delim)) {
    *(result++) = item;
  }
}

inline std::vector<std::string> split(const std::string& s, char delim) {
  std::vector<std::string> elems;
  split(s, delim, std::back_inserter(elems));
  return elems;
}

inline bool replace(std::string& str, const std::string& from,
                    const std::string& to) {
  auto start_pos = str.find(from);
  if (start_pos == std::string::npos) return false;
  str.replace(start_pos, from.length(), to);
  return true;
}

inline int replaceAll(std::string& str, const std::string& from,
                      const std::string& to) {
  if (from.empty()) return 0;
  int retval = 0;
  size_t start_pos = 0;
  while ((start_pos = str.find(from, start_pos)) != std::string::npos) {
    retval++;
    str.replace(start_pos, from.length(), to);
    start_pos += to.length();  // In case 'to' contains 'from', like replacing
                               // 'x' with 'yx'
  }
  return retval;
}

// Keep peer-supplied software identifiers printable and bounded in logs.
inline std::string softwareForLog(const std::string& software) {
  if (software.empty()) return "unknown";
  constexpr size_t kMaxSoftwareBytes = 128;
  std::string value = software.substr(0, kMaxSoftwareBytes);
  for (char& c : value) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte >= 0x7f) c = '?';
  }
  if (value.size() < software.size()) value += "...";
  return value;
}

// A peer sent a packet that fails authentication, has an unexpected type, or
// has an unparsable payload.
class MalformedPacketError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

template <typename T>
inline T stringToProto(const string& s) {
  T t;
  if (!t.ParseFromString(s)) {
    // Payloads come from peers; let the connection's handler reject them.
    throw MalformedPacketError("Error parsing " + string(t.GetTypeName()));
  }
  return t;
}

template <typename T>
inline string protoToString(const T& t) {
  string s;
  if (!t.SerializeToString(&s)) {
    STFATAL << "Error serializing proto to string";
  }
  return s;
}

/**
 * Wait on a fd to have data available.
 *
 * @return true if the fd is readable, or has hung up, errored, or become
 *   invalid, so the caller's read reports the condition; false if the timeout
 *   is reached or the call is interrupted by a syscall.
 */
inline bool waitOnSocketData(int fd, int64_t sec = 1, int64_t usec = 0) {
#ifdef WIN32
  // WSAPoll (rather than select) so there is no FD_SETSIZE ceiling and an
  // invalid socket surfaces as POLLNVAL, matching poll() below.
  WSAPOLLFD pollFd = {};
  pollFd.fd = static_cast<SOCKET>(fd);
  pollFd.events = POLLRDNORM | POLLRDBAND;
  const int timeoutMs = static_cast<int>(sec * 1000 + usec / 1000);
  VLOG(4) << "Before polling sockFd";
  const int pollResult = ::WSAPoll(&pollFd, 1, timeoutMs);
  if (pollResult < 0) {
    const int err = WSAGetLastError();
    if (err == WSAEINTR) {
      // Interrupted by the signal, the caller will retry.
      return false;
    }
    if (err == WSAENOTSOCK || err == WSAEINVAL) {
      // Invalid socket: surface it like poll() reports POLLNVAL so the
      // caller's read observes the condition instead of hanging.
      return true;
    }
    FATAL_FAIL(pollResult);
  }
  return pollResult > 0 &&
         (pollFd.revents &
          (POLLRDNORM | POLLRDBAND | POLLHUP | POLLERR | POLLNVAL)) != 0;
#else
  struct pollfd pollFd = {fd, POLLIN, 0};
  const int timeoutMs = static_cast<int>(sec * 1000 + usec / 1000);
  const int pollResult = poll(&pollFd, 1, timeoutMs);
  if (pollResult < 0) {
    if (errno == EINTR) {
      return false;
    } else {
      FATAL_FAIL(pollResult);
    }
  }
  return pollResult > 0 &&
         (pollFd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0;
#endif
}

/**
 * Check whether a fd would accept a write right now without blocking.
 *
 * @return true if the fd is writable, or false if its buffer is full, the fd
 *   was closed under us, or the check is interrupted by a syscall.
 */
inline bool isSocketWritable(int fd, int64_t sec = 0, int64_t usec = 0) {
#ifdef WIN32
  WSAPOLLFD pollFd = {};
  pollFd.fd = static_cast<SOCKET>(fd);
  pollFd.events = POLLWRNORM;
  const int timeoutMs = static_cast<int>(sec * 1000 + usec / 1000);
  const int pollResult = ::WSAPoll(&pollFd, 1, timeoutMs);
  if (pollResult < 0) {
    const int err = WSAGetLastError();
    if (err == WSAEINTR || err == WSAENOTSOCK || err == WSAEINVAL) {
      // EINTR: interrupted by a signal. ENOTSOCK/EINVAL: the fd was closed
      // under us (e.g. client disconnected). Returning false is safe:
      // callers use this as a non-blocking "can I write more?" poll.
      return false;
    }
    FATAL_FAIL(pollResult);
  }
  // POLLNVAL is deliberately excluded: an fd closed under us reports "not
  // writable" here, matching the poll() branch below.
  return pollResult > 0 &&
         (pollFd.revents & (POLLWRNORM | POLLWRBAND | POLLHUP | POLLERR)) != 0;
#else
  struct pollfd pollFd = {fd, POLLOUT, 0};
  const int timeoutMs = static_cast<int>(sec * 1000 + usec / 1000);
  const int pollResult = poll(&pollFd, 1, timeoutMs);
  if (pollResult < 0) {
    if (errno == EINTR) {
      return false;
    } else {
      FATAL_FAIL(pollResult);
    }
  }
  // POLLNVAL is deliberately excluded: an fd closed under us reports "not
  // writable" here, matching the EBADF handling in the select() branch.
  return pollResult > 0 &&
         (pollFd.revents & (POLLOUT | POLLERR | POLLHUP)) != 0;
#endif
}

/**
 * @brief Toggles blocking mode on a socket.
 * @return false on failure, with GetErrno() set.
 */
inline bool setSocketBlocking(int fd, bool blocking) {
#ifdef WIN32
  u_long nonBlocking = blocking ? 0 : 1;
  return ::ioctlsocket(fd, FIONBIO, &nonBlocking) == 0;
#else
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  flags = blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
  return ::fcntl(fd, F_SETFL, flags) == 0;
#endif
}

/** @brief Length of a pathname AF_UNIX address, including the trailing NUL. */
inline socklen_t unixAddressLength(const sockaddr_un& address) {
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                strlen(address.sun_path) + 1);
}

inline string genRandomAlphaNum(int len) {
  static const char alphanum[] =
      "0123456789"
      "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
      "abcdefghijklmnopqrstuvwxyz";
  string s(len, '\0');

  for (int i = 0; i < len; ++i) {
    s[i] = alphanum[randombytes_uniform(sizeof(alphanum) - 1)];
  }

  return s;
}

/** @brief OS temporary directory, with a trailing separator. */
string GetTempDirectory();

/** @brief Per-user token used in HTM IPC socket names (uid on Unix, username
 * on Windows). */
inline string GetHtmIpcUser() {
#ifdef WIN32
  char name[256];
  DWORD size = static_cast<DWORD>(sizeof(name));
  if (!GetUserNameA(name, &size) || size == 0) {
    return "user";
  }
  string s(name);
  for (char& c : s) {
    if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
      c = '_';
    }
  }
  return s.empty() ? string("user") : s;
#else
  return to_string(getuid());
#endif
}

inline void HandleTerminate() {
  static bool first = true;
  if (first) {
    first = false;
  } else {
    // If we are recursively terminating, just bail
    return;
  }
  std::set_terminate([]() -> void {
    std::exception_ptr eptr = std::current_exception();
    if (eptr) {
      try {
        std::rethrow_exception(eptr);
      } catch (const std::exception& e) {
        STFATAL << "Uncaught c++ exception: " << e.what();
      }
    } else {
      STFATAL << "Uncaught c++ exception (unknown)";
    }
  });
}

inline void InterruptSignalHandler(int signum) {
  CLOG(INFO, "stderr") << endl
                       << "Got interrupt (perhaps ctrl+c?): " << signum
                       << ".  Exiting." << endl;
  ::exit(signum);
}

inline void TerminateSignalHandler(int signum) {
  CLOG(INFO, "stderr") << endl
                       << "Got terminate signal: " << signum << ".  Exiting."
                       << endl;
  ::exit(signum);
}

}  // namespace et

inline bool operator==(const google::protobuf::MessageLite& msg_a,
                       const google::protobuf::MessageLite& msg_b) {
  return (msg_a.GetTypeName() == msg_b.GetTypeName()) &&
         (msg_a.SerializeAsString() == msg_b.SerializeAsString());
}

inline bool operator!=(const google::protobuf::MessageLite& msg_a,
                       const google::protobuf::MessageLite& msg_b) {
  return (msg_a.GetTypeName() != msg_b.GetTypeName()) ||
         (msg_a.SerializeAsString() != msg_b.SerializeAsString());
}

#endif
