/* Acknowledgement: this file gathers config file parsing related functions in
 * libssh */
#pragma once
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "Headers.hpp"
#include "PlatformUtils.hpp"
#include "SocksUtils.hpp"
#include "TimeParser.hpp"

/* This is needed for a standard getpwuid_r on opensolaris */
#define _POSIX_PTHREAD_SEMANTICS
// #include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
// #include <netinet/in.h>
// #include <pwd.h>
// #include <sys/socket.h>
#include <sys/types.h>
#if __FreeBSD__
#define _WITH_GETLINE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif /* HAVE_SYS_TIME_H */

using namespace std;

#define MAX_LINE_SIZE 1024

#define SAFE_FREE(x)   \
  do {                 \
    if ((x) != NULL) { \
      free(x);         \
      x = NULL;        \
    }                  \
  } while (0)

#ifndef MAX_BUF_SIZE
#define MAX_BUF_SIZE 4096
#endif

#ifdef _MSC_VER
#define strncasecmp _strnicmp
#define strcasecmp _stricmp
#endif

/**
 * @brief Enumerates keywords recognized when parsing ~/.ssh/config.
 */
enum ssh_config_opcode_e {
  SOC_UNSUPPORTED = -1,
  SOC_HOST,
  SOC_HOSTNAME,
  SOC_MATCH,
  SOC_PORT,
  SOC_USERNAME,
  SOC_TIMEOUT,
  SOC_PROTOCOL,
  SOC_STRICTHOSTKEYCHECK,
  SOC_KNOWNHOSTS,
  SOC_PROXYCOMMAND,
  SOC_GSSAPISERVERIDENTITY,
  SOC_GSSAPICLIENTIDENTITY,
  SOC_GSSAPIDELEGATECREDENTIALS,
  SOC_INCLUDE,
  SOC_PROXYJUMP,
  SOC_FORWARDAGENT,
  SOC_IDENTITYAGENT,
  SOC_LOCALFORWARD,
  SOC_SETENV,
  SOC_SERVERALIVEINTERVAL,
  SOC_CLEARALLFORWARDINGS,
  SOC_EXITONFORWARDFAILURE,
  SOC_BATCHMODE,
  SOC_REMOTECOMMAND,
  SOC_CONTROLMASTER,
  SOC_CONTROLPATH,
  SOC_CONTROLPERSIST,
  SOC_REMOTEFORWARD,
  SOC_DYNAMICFORWARD,
  SOC_SENDENV,
  SOC_END /* Keep this one last in the list */
};

/**
 * @brief Enumerates configuration options exposed through the public API.
 */
enum ssh_options_e {
  SSH_OPTIONS_HOST,
  SSH_OPTIONS_PORT,
  SSH_OPTIONS_PORT_STR,
  SSH_OPTIONS_FD,
  SSH_OPTIONS_USER,
  SSH_OPTIONS_SSH_DIR,
  SSH_OPTIONS_IDENTITY,
  SSH_OPTIONS_ADD_IDENTITY,
  SSH_OPTIONS_KNOWNHOSTS,
  SSH_OPTIONS_TIMEOUT,
  SSH_OPTIONS_TIMEOUT_USEC,
  SSH_OPTIONS_SSH1,
  SSH_OPTIONS_SSH2,
  SSH_OPTIONS_LOG_VERBOSITY,
  SSH_OPTIONS_LOG_VERBOSITY_STR,
  SSH_OPTIONS_CIPHERS_C_S,
  SSH_OPTIONS_CIPHERS_S_C,
  SSH_OPTIONS_COMPRESSION_C_S,
  SSH_OPTIONS_COMPRESSION_S_C,
  SSH_OPTIONS_PROXYCOMMAND,
  SSH_OPTIONS_BINDADDR,
  SSH_OPTIONS_STRICTHOSTKEYCHECK,
  SSH_OPTIONS_COMPRESSION,
  SSH_OPTIONS_COMPRESSION_LEVEL,
  SSH_OPTIONS_KEY_EXCHANGE,
  SSH_OPTIONS_HOSTKEYS,
  SSH_OPTIONS_GSSAPI_SERVER_IDENTITY,
  SSH_OPTIONS_GSSAPI_CLIENT_IDENTITY,
  SSH_OPTIONS_GSSAPI_DELEGATE_CREDENTIALS,
  SSH_OPTIONS_HMAC_C_S,
  SSH_OPTIONS_HMAC_S_C,
  SSH_OPTIONS_PROXYJUMP,
  SSH_OPTIONS_FORWARDAGENT,
  SSH_OPTIONS_IDENTITYAGENT,
  SSH_OPTIONS_LOCALFORWARD,
  SSH_OPTIONS_SETENV,
  SSH_OPTIONS_SERVERALIVEINTERVAL,
  SSH_OPTIONS_CLEARALLFORWARDINGS,
  SSH_OPTIONS_EXITONFORWARDFAILURE,
  SSH_OPTIONS_BATCHMODE,
  SSH_OPTIONS_REMOTECOMMAND,
  SSH_OPTIONS_CONTROLMASTER,
  SSH_OPTIONS_CONTROLPATH,
  SSH_OPTIONS_CONTROLPERSIST,
  SSH_OPTIONS_REMOTEFORWARD,
  SSH_OPTIONS_DYNAMICFORWARD,
  SSH_OPTIONS_SENDENV
};

/**
 * @brief Minimal structure mirroring libssh's `Options`.
 */
struct Options {
  char* username;
  char* host;
  char* sshdir;
  char* knownhosts;
  char* ProxyCommand;
  char* ProxyJump;
  unsigned long timeout; /* seconds */
  unsigned int port;
  int StrictHostKeyChecking;
  int ssh2;
  int ssh1;
  char* gss_server_identity;
  char* gss_client_identity;
  int gss_delegate_creds;
  int forward_agent;
  char* identity_agent;
  // Tunnel specs in the same form -L/-R/-D accept (bind:port:host:hostport).
  vector<string> local_forwards;
  vector<string> remote_forwards;
  vector<string> dynamic_forwards;
  vector<pair<string, string>> env_vars;
  // SendEnv patterns, in file order. A pattern starting with '-' is consumed
  // while parsing and never stored.
  vector<string> send_env;
  // OpenSSH session options used for local -G/-o queries (not mux behavior).
  unsigned long server_alive_interval;
  int clear_all_forwardings;
  int exit_on_forward_failure;
  int batch_mode;
  char* remote_command;
  char* control_master;
  char* control_path;
  char* control_persist;
  // "Match final" blocks apply in a second pass over the configuration.
  bool want_final_pass;
  bool final_pass;
};

// Free all allocated fields in an Options struct
inline void freeOptionsFields(Options* opts) {
  SAFE_FREE(opts->username);
  SAFE_FREE(opts->host);
  SAFE_FREE(opts->sshdir);
  SAFE_FREE(opts->knownhosts);
  SAFE_FREE(opts->ProxyCommand);
  SAFE_FREE(opts->ProxyJump);
  SAFE_FREE(opts->gss_server_identity);
  SAFE_FREE(opts->gss_client_identity);
  SAFE_FREE(opts->identity_agent);
  SAFE_FREE(opts->remote_command);
  SAFE_FREE(opts->control_master);
  SAFE_FREE(opts->control_path);
  SAFE_FREE(opts->control_persist);
}

/**
 * @brief Maps keyword strings to their opcodes for parser lookup.
 */
struct ssh_config_keyword_table_s {
  const char* name;
  enum ssh_config_opcode_e opcode;
};

static struct ssh_config_keyword_table_s ssh_config_keyword_table[] = {
    {"host", SOC_HOST},
    {"hostname", SOC_HOSTNAME},
    {"match", SOC_MATCH},
    {"port", SOC_PORT},
    {"user", SOC_USERNAME},
    {"connecttimeout", SOC_TIMEOUT},
    {"protocol", SOC_PROTOCOL},
    {"stricthostkeychecking", SOC_STRICTHOSTKEYCHECK},
    {"userknownhostsfile", SOC_KNOWNHOSTS},
    {"proxycommand", SOC_PROXYCOMMAND},
    {"gssapiserveridentity", SOC_GSSAPISERVERIDENTITY},
    {"gssapiclientidentity", SOC_GSSAPICLIENTIDENTITY},
    {"gssapidelegatecredentials", SOC_GSSAPIDELEGATECREDENTIALS},
    {"include", SOC_INCLUDE},
    {"proxyjump", SOC_PROXYJUMP},
    {"forwardagent", SOC_FORWARDAGENT},
    {"identityagent", SOC_IDENTITYAGENT},
    {"localforward", SOC_LOCALFORWARD},
    {"setenv", SOC_SETENV},
    {"serveraliveinterval", SOC_SERVERALIVEINTERVAL},
    {"clearallforwardings", SOC_CLEARALLFORWARDINGS},
    {"exitonforwardfailure", SOC_EXITONFORWARDFAILURE},
    {"batchmode", SOC_BATCHMODE},
    {"remotecommand", SOC_REMOTECOMMAND},
    {"controlmaster", SOC_CONTROLMASTER},
    {"controlpath", SOC_CONTROLPATH},
    {"controlpersist", SOC_CONTROLPERSIST},
    {"remoteforward", SOC_REMOTEFORWARD},
    {"dynamicforward", SOC_DYNAMICFORWARD},
    {"sendenv", SOC_SENDENV},
    {NULL, SOC_UNSUPPORTED}};

/** @brief Returns the opcode associated with the given keyword string. */
static enum ssh_config_opcode_e ssh_config_get_opcode(char* keyword) {
  int i;

  for (i = 0; ssh_config_keyword_table[i].name != NULL; i++) {
    if (strcasecmp(keyword, ssh_config_keyword_table[i].name) == 0) {
      return ssh_config_keyword_table[i].opcode;
    }
  }

  return SOC_UNSUPPORTED;
}

/**
 * @brief Splits the arguments of a keyword into words like OpenSSH's
 * argv_split(): blanks separate words, quotes may start anywhere in a word and
 * are removed (so `TERM="xterm-256color"` yields `TERM=xterm-256color`), a
 * backslash escapes a quote, a backslash or a space, and an unquoted '#' at the
 * start of a word ends the line.
 */
static vector<string> split_config_words(const string& line) {
  vector<string> words;
  size_t pos = 0;
  while (pos < line.size()) {
    while (pos < line.size() &&
           isblank(static_cast<unsigned char>(line[pos]))) {
      pos++;
    }
    if (pos >= line.size() || line[pos] == '#') {
      break;
    }
    string word;
    char quote = 0;
    for (; pos < line.size(); pos++) {
      const char c = line[pos];
      if (quote == 0 && isblank(static_cast<unsigned char>(c))) {
        break;
      }
      if (c == '\\' && pos + 1 < line.size()) {
        const char next = line[pos + 1];
        if (next == '"' || next == '\'' || next == '\\' ||
            (quote == 0 && next == ' ')) {
          word += next;
          pos++;
          continue;
        }
      }
      if (quote == 0 && (c == '"' || c == '\'')) {
        quote = c;
      } else if (c == quote) {
        quote = 0;
      } else {
        word += c;
      }
    }
    if (!word.empty()) {
      words.push_back(word);
    }
  }
  return words;
}

/** @brief Parses a single line of ssh config, updating the provided Options. */
static int ssh_config_parse_line(const char* targethost,
                                 struct Options* options, const char* line,
                                 unsigned int count, int* parsing, int seen[],
                                 const char* fileDir);

inline char* ssh_get_user_home_dir(void) {
  optional<string> home = et::GetAccountHomeDirectory();
  if (!home) {
    const char* envHome = getenv("HOME");
    if (envHome == NULL) {
      return NULL;
    }
    home = string(envHome);
  }
  return strdup(home->c_str());
}

inline char* ssh_get_local_username(void) {
  const optional<string> name = et::GetAccountUsername();
  return name ? strdup(name->c_str()) : NULL;
}

inline char* ssh_lowercase(const char* str) {
  char *n, *p;

  if (str == NULL) {
    return NULL;
  }

  n = strdup(str);
  if (n == NULL) {
    return NULL;
  }

  for (p = n; *p; p++) {
    *p = tolower(*p);
  }

  return n;
}

/*
 * Returns true if the given string matches the pattern (which may contain ?
 * and * as wildcards), and zero if it does not match.
 */
static int match_pattern(const char* s, const char* pattern) {
  if (s == NULL || pattern == NULL) {
    return 0;
  }

  for (;;) {
    /* If at end of pattern, accept if also at end of string. */
    if (*pattern == '\0') {
      return (*s == '\0');
    }

    if (*pattern == '*') {
      /* Skip the asterisk. */
      pattern++;

      /* If at end of pattern, accept immediately. */
      if (!*pattern) return 1;

      /* If next character in pattern is known, optimize. */
      if (*pattern != '?' && *pattern != '*') {
        /*
         * Look instances of the next character in
         * pattern, and try to match starting from
         * those.
         */
        for (; *s; s++)
          if (*s == *pattern && match_pattern(s + 1, pattern + 1)) {
            return 1;
          }
        /* Failed. */
        return 0;
      }
      /*
       * Move ahead one character at a time and try to
       * match at each position.
       */
      for (; *s; s++) {
        if (match_pattern(s, pattern)) {
          return 1;
        }
      }
      /* Failed. */
      return 0;
    }
    /*
     * There must be at least one more character in the string.
     * If we are at the end, fail.
     */
    if (!*s) {
      return 0;
    }

    /* Check if the next character of the string is acceptable. */
    if (*pattern != '?' && *pattern != *s) {
      return 0;
    }

    /* Move to the next character, both in string and in pattern. */
    s++;
    pattern++;
  }

  /* NOTREACHED */
  return 0;
}

/*
 * Tries to match the string against the comma-separated sequence of subpatterns
 * (each possibly preceded by ! to indicate negation).
 * Returns -1 if negation matches, 1 if there is a positive match, 0 if there is
 * no match at all.
 */
static int match_pattern_list(const char* string, const char* pattern,
                              unsigned int len, int dolower) {
  char sub[1024];
  int negated;
  int got_positive;
  unsigned int i, subi;

  got_positive = 0;
  for (i = 0; i < len;) {
    /* Check if the subpattern is negated. */
    if (pattern[i] == '!') {
      negated = 1;
      i++;
    } else {
      negated = 0;
    }

    /*
     * Extract the subpattern up to a comma or end.  Convert the
     * subpattern to lowercase.
     */
    for (subi = 0; i < len && subi < sizeof(sub) - 1 && pattern[i] != ',';
         subi++, i++) {
      sub[subi] = dolower && isupper(pattern[i]) ? (char)tolower(pattern[i])
                                                 : pattern[i];
    }

    /* If subpattern too long, return failure (no match). */
    if (subi >= sizeof(sub) - 1) {
      return 0;
    }

    /* If the subpattern was terminated by a comma, skip the comma. */
    if (i < len && pattern[i] == ',') {
      i++;
    }

    /* Null-terminate the subpattern. */
    sub[subi] = '\0';

    /* Try to match the subpattern against the string. */
    if (match_pattern(string, sub)) {
      if (negated) {
        return -1; /* Negative */
      } else {
        got_positive = 1; /* Positive */
      }
    }
  }

  /*
   * Return success if got a positive match.  If there was a negative
   * match, we have already returned -1 and never get here.
   */
  return got_positive;
}

/*
 * Tries to match the host name (which must be in all lowercase) against the
 * comma-separated sequence of subpatterns (each possibly preceded by ! to
 * indicate negation).
 * Returns -1 if negation matches, 1 if there is a positive match, 0 if there
 * is no match at all.
 */
inline int match_hostname(const char* host, const char* pattern,
                          unsigned int len) {
  return match_pattern_list(host, pattern, len, 1);
}

/**
 * @brief Expand a directory starting with a tilde '~'
 *
 * @param[in]  d        The directory to expand.
 *
 * @return              The expanded directory, NULL on error.
 */
inline char* ssh_path_expand_tilde(const char* d) {
  char *h = NULL, *r;
  const char* p;
  int ld;
  int lh = 0;

  if (d[0] != '~') {
    return strdup(d);
  }
  d++;

  /* handle ~user/path */

  p = strchr(d, '/');
  if (p != NULL && p > d) {
#ifdef WIN32
    STFATAL << "~user/path format not supported on windows";
#else
    struct passwd* pw;
    size_t s = p - d;
    char u[128];

    if (s >= sizeof(u)) {
      return NULL;
    }
    memcpy(u, d, s);
    u[s] = '\0';
    pw = getpwnam(u);
    if (pw == NULL) {
      return NULL;
    }
    ld = strlen(p);
    h = strdup(pw->pw_dir);
#endif
  } else {
    ld = strlen(d);
    p = (char*)d;
    h = ssh_get_user_home_dir();
  }
  if (h == NULL) {
    return NULL;
  }
  lh = strlen(h);

  r = static_cast<char*>(malloc(ld + lh + 1));
  if (r == NULL) {
    SAFE_FREE(h);
    return NULL;
  }

  if (lh > 0) {
    memcpy(r, h, lh);
  }
  SAFE_FREE(h);
  memcpy(r + lh, p, ld + 1);

  return r;
}

inline char* ssh_path_expand_escape(struct Options* options, const char* s) {
  char host[NI_MAXHOST];
  char buf[MAX_BUF_SIZE];
  char *r, *x = NULL;
  const char* p;
  int i, l;

  r = ssh_path_expand_tilde(s);
  if (r == NULL) {
    CLOG(INFO, "stderr") << "error" << endl;
    return NULL;
  }

  if (strlen(r) > MAX_BUF_SIZE) {
    CLOG(INFO, "stderr") << "string to expand too long" << endl;
    free(r);
    return NULL;
  }

  p = r;
  buf[0] = '\0';

  for (i = 0; *p != '\0'; p++) {
    if (*p != '%') {
      buf[i] = *p;
      i++;
      if (i >= MAX_BUF_SIZE) {
        free(r);
        return NULL;
      }
      buf[i] = '\0';
      continue;
    }

    p++;
    if (*p == '\0') {
      break;
    }

    switch (*p) {
      case 'd':
        x = strdup(options->sshdir);
        break;
      case 'u':
        x = ssh_get_local_username();
        break;
      case 'l':
        if (gethostname(host, sizeof(host) == 0)) {
          x = strdup(host);
        }
        break;
      case 'h':
        x = strdup(options->host);
        break;
      case 'r':
        x = strdup(options->username);
        break;
      case 'p':
        if (options->port < 65536) {
          char tmp[6];

          snprintf(tmp, sizeof(tmp), "%u", options->port);
          x = strdup(tmp);
        }
        break;
      default:
        CLOG(INFO, "stderr") << "Wrong escape sequence detected" << endl;
        free(r);
        return NULL;
    }

    if (x == NULL) {
      CLOG(INFO, "stderr") << "error" << endl;
      free(r);
      return NULL;
    }

    i += strlen(x);
    if (i >= MAX_BUF_SIZE) {
      CLOG(INFO, "stderr") << "String too long" << endl;
      free(x);
      free(r);
      return NULL;
    }
    l = strlen(buf);
    strncpy(buf + l, x, sizeof(buf) - l - 1);
    buf[i] = '\0';
    SAFE_FREE(x);
  }

  free(r);
  return strdup(buf);
#undef MAX_BUF_SIZE
}

// ssh_options_set
/**
 * @brief This function can set all possible ssh options.
 *
 * @param  session An allocated SSH session structure.
 *
 * @param  type The option type to set. This could be one of the
 *              following:
 *
 *              - SSH_OPTIONS_HOST:
 *                The hostname or ip address to connect to (const char *).
 *
 *              - SSH_OPTIONS_PORT:
 *                The port to connect to (unsigned int).
 *
 *              - SSH_OPTIONS_PORT_STR:
 *                The port to connect to (const char *).
 *
 *              - SSH_OPTIONS_FD:
 *                The file descriptor to use (socket_t).\n
 *                \n
 *                If you wish to open the socket yourself for a reason
 *                or another, set the file descriptor. Don't forget to
 *                set the hostname as the hostname is used as a key in
 *                the known_host mechanism.
 *
 *              - SSH_OPTIONS_BINDADDR:
 *                The address to bind the client to (const char *).
 *
 *              - SSH_OPTIONS_USER:
 *                The username for authentication (const char *).\n
 *                \n
 *                If the value is NULL, the username is set to the
 *                default username.
 *
 *              - SSH_OPTIONS_SSH_DIR:
 *                Set the ssh directory (const char *,format string).\n
 *                \n
 *                If the value is NULL, the directory is set to the
 *                default ssh directory.\n
 *                \n
 *                The ssh directory is used for files like known_hosts
 *                and identity (private and public key). It may include
 *                "%s" which will be replaced by the user home
 *                directory.
 *
 *              - SSH_OPTIONS_KNOWNHOSTS:
 *                Set the known hosts file name (const char *,format string).\n
 *                \n
 *                If the value is NULL, the directory is set to the
 *                default known hosts file, normally
 *                ~/.ssh/known_hosts.\n
 *                \n
 *                The known hosts file is used to certify remote hosts
 *                are genuine. It may include "%s" which will be
 *                replaced by the user home directory.
 *
 *              - SSH_OPTIONS_IDENTITY:
 *                Set the identity file name (const char *,format string).\n
 *                \n
 *                By default identity, id_dsa and id_rsa are checked.\n
 *                \n
 *                The identity file used authenticate with public key.
 *                It may include "%s" which will be replaced by the
 *                user home directory.
 *
 *              - SSH_OPTIONS_TIMEOUT:
 *                Set a timeout for the connection in seconds (long).
 *
 *              - SSH_OPTIONS_TIMEOUT_USEC:
 *                Set a timeout for the connection in micro seconds
 *                        (long).
 *
 *              - SSH_OPTIONS_SSH1:
 *                Allow or deny the connection to SSH1 servers
 *                (int, 0 is false).
 *
 *              - SSH_OPTIONS_SSH2:
 *                Allow or deny the connection to SSH2 servers
 *                (int, 0 is false).
 *
 *              - SSH_OPTIONS_LOG_VERBOSITY:
 *                Set the session logging verbosity (int).\n
 *                \n
 *                The verbosity of the messages. Every log smaller or
 *                equal to verbosity will be shown.
 *                - SSH_LOG_NOLOG: No logging
 *                - SSH_LOG_RARE: Rare conditions or warnings
 *                - SSH_LOG_ENTRY: API-accessible entrypoints
 *                - SSH_LOG_PACKET: Packet id and size
 *                - SSH_LOG_FUNCTIONS: Function entering and leaving
 *
 *              - SSH_OPTIONS_LOG_VERBOSITY_STR:
 *                Set the session logging verbosity (const char *).\n
 *                \n
 *                The verbosity of the messages. Every log smaller or
 *                equal to verbosity will be shown.
 *                - SSH_LOG_NOLOG: No logging
 *                - SSH_LOG_RARE: Rare conditions or warnings
 *                - SSH_LOG_ENTRY: API-accessible entrypoints
 *                - SSH_LOG_PACKET: Packet id and size
 *                - SSH_LOG_FUNCTIONS: Function entering and leaving
 *                \n
 *                See the corresponding numbers in libssh.h.
 *
 *              - SSH_OPTIONS_AUTH_CALLBACK:
 *                Set a callback to use your own authentication function
 *                (function pointer).
 *
 *              - SSH_OPTIONS_AUTH_USERDATA:
 *                Set the user data passed to the authentication
 *                function (generic pointer).
 *
 *              - SSH_OPTIONS_LOG_CALLBACK:
 *                Set a callback to use your own logging function
 *                (function pointer).
 *
 *              - SSH_OPTIONS_LOG_USERDATA:
 *                Set the user data passed to the logging function
 *                (generic pointer).
 *
 *              - SSH_OPTIONS_STATUS_CALLBACK:
 *                Set a callback to show connection status in realtime
 *                (function pointer).\n
 *                \n
 *                @code
 *                fn(void *arg, float status)
 *                @endcode
 *                \n
 *                During ssh_connect(), libssh will call the callback
 *                with status from 0.0 to 1.0.
 *
 *              - SSH_OPTIONS_STATUS_ARG:
 *                Set the status argument which should be passed to the
 *                status callback (generic pointer).
 *
 *              - SSH_OPTIONS_CIPHERS_C_S:
 *                Set the symmetric cipher client to server (const char *,
 *                comma-separated list).
 *
 *              - SSH_OPTIONS_CIPHERS_S_C:
 *                Set the symmetric cipher server to client (const char *,
 *                comma-separated list).
 *
 *              - SSH_OPTIONS_KEY_EXCHANGE:
 *                Set the key exchange method to be used (const char *,
 *                comma-separated list). ex:
 *                "ecdh-sha2-nistp256,diffie-hellman-group14-sha1,diffie-hellman-group1-sha1"
 *
 *              - SSH_OPTIONS_HOSTKEYS:
 *                Set the preferred server host key types (const char *,
 *                comma-separated list). ex:
 *                "ssh-rsa,ssh-dss,ecdh-sha2-nistp256"
 *
 *              - SSH_OPTIONS_COMPRESSION_C_S:
 *                Set the compression to use for client to server
 *                communication (const char *, "yes", "no" or a specific
 *                algorithm name if needed ("zlib","zlib@openssh.com","none").
 *
 *              - SSH_OPTIONS_COMPRESSION_S_C:
 *                Set the compression to use for server to client
 *                communication (const char *, "yes", "no" or a specific
 *                algorithm name if needed ("zlib","zlib@openssh.com","none").
 *
 *              - SSH_OPTIONS_COMPRESSION:
 *                Set the compression to use for both directions
 *                communication (const char *, "yes", "no" or a specific
 *                algorithm name if needed ("zlib","zlib@openssh.com","none").
 *
 *              - SSH_OPTIONS_COMPRESSION_LEVEL:
 *                Set the compression level to use for zlib functions. (int,
 *                value from 1 to 9, 9 being the most efficient but slower).
 *
 *              - SSH_OPTIONS_STRICTHOSTKEYCHECK:
 *                Set the parameter StrictHostKeyChecking to avoid
 *                asking about a fingerprint (int, 0 = false).
 *
 *              - SSH_OPTIONS_PROXYCOMMAND:
 *                Set the command to be executed in order to connect to
 *                server (const char *).
 *
 *              - SSH_OPTIONS_GSSAPI_SERVER_IDENTITY
 *                Set it to specify the GSSAPI server identity that libssh
 *                should expect when connecting to the server (const char *).
 *
 *              - SSH_OPTIONS_GSSAPI_CLIENT_IDENTITY
 *                Set it to specify the GSSAPI client identity that libssh
 *                should expect when connecting to the server (const char *).
 *
 *              - SSH_OPTIONS_GSSAPI_DELEGATE_CREDENTIALS
 *                Set it to specify that GSSAPI should delegate credentials
 *                to the server (int, 0 = false).
 *
 * @param  value The value to set. This is a generic pointer and the
 *               datatype which is used should be set according to the
 *               type set.
 *
 * @return       0 on success, < 0 on error.
 */

/** @brief `*` bind address means every interface. ET listens on 0.0.0.0. */
inline string normalizeSshListenToken(string listen) {
  if (listen.size() >= 2 && listen[0] == '*' && listen[1] == ':') {
    return "0.0.0.0" + listen.substr(1);
  }
  return listen;
}

/**
 * @brief Turn an ssh_config forward ("[bind:]port host:hostport" or the
 *        colon form used by -o) into one ET tunnel spec.
 */
inline string sshForwardArgumentsToTunnelSpec(const string& value) {
  size_t start = 0;
  while (start < value.size() &&
         isblank(static_cast<unsigned char>(value[start]))) {
    start++;
  }
  size_t end = value.size();
  while (end > start && isblank(static_cast<unsigned char>(value[end - 1]))) {
    end--;
  }
  string trimmed = value.substr(start, end - start);
  if (trimmed.empty()) {
    return "";
  }
  size_t splitAt = trimmed.find_first_of(" \t");
  if (splitAt == string::npos) {
    return normalizeSshListenToken(trimmed);
  }
  string listen = normalizeSshListenToken(trimmed.substr(0, splitAt));
  size_t destStart = trimmed.find_first_not_of(" \t", splitAt);
  if (destStart == string::npos) {
    return listen;
  }
  size_t destEnd = trimmed.size();
  while (destEnd > destStart &&
         isblank(static_cast<unsigned char>(trimmed[destEnd - 1]))) {
    destEnd--;
  }
  return listen + ":" + trimmed.substr(destStart, destEnd - destStart);
}

/** @brief Bracket-aware ':' field split for forward tunnel specs. */
inline vector<string> splitSshForwardSpecFields(const string& input) {
  vector<string> parts;
  string current;
  bool inBrackets = false;
  for (char c : input) {
    if (c == '[') {
      inBrackets = true;
      current += c;
    } else if (c == ']') {
      inBrackets = false;
      current += c;
    } else if (c == ':' && !inBrackets) {
      parts.push_back(current);
      current.clear();
    } else {
      current += c;
    }
  }
  parts.push_back(current);
  return parts;
}

inline bool isSshForwardPortToken(const string& value) {
  if (value.empty() || value.find_first_not_of("0123456789") != string::npos) {
    return false;
  }
  // Match parseTcpPort / avoid stoi overflow: reject out-of-range digit ports.
  errno = 0;
  char* end = nullptr;
  const long parsed = strtol(value.c_str(), &end, 10);
  if (end == nullptr || end != value.c_str() + value.size() ||
      errno == ERANGE || parsed < 1 || parsed > 65535) {
    return false;
  }
  return true;
}

/**
 * @brief True when `start-end` is a numeric port range processEtStyleTunnelArg
 *        can parse (exactly one '-', both sides valid TCP ports).
 */
inline bool isSshForwardPortRangeToken(const string& value) {
  const size_t dash = value.find('-');
  if (dash == string::npos || value.find('-', dash + 1) != string::npos) {
    return false;
  }
  const string start = value.substr(0, dash);
  const string end = value.substr(dash + 1);
  return isSshForwardPortToken(start) && isSshForwardPortToken(end);
}

/**
 * @brief True when a:b is a port:port or equal-length port-range pair that
 *        processEtStyleTunnelArg accepts. Rejects one-sided ranges and unequal
 *        range lengths that the tunnel parser would throw on later.
 */
inline bool isValidEtStylePortPortPair(const string& a, const string& b) {
  const bool aIsPort = isSshForwardPortToken(a);
  const bool bIsPort = isSshForwardPortToken(b);
  if (aIsPort && bIsPort) {
    return true;
  }
  if (!isSshForwardPortRangeToken(a) || !isSshForwardPortRangeToken(b)) {
    return false;
  }
  const size_t aDash = a.find('-');
  const size_t bDash = b.find('-');
  // Ports already validated as 1..65535 digit tokens; strtol cannot overflow.
  const long sourceStart = strtol(a.substr(0, aDash).c_str(), nullptr, 10);
  const long sourceEnd = strtol(a.substr(aDash + 1).c_str(), nullptr, 10);
  const long destStart = strtol(b.substr(0, bDash).c_str(), nullptr, 10);
  const long destEnd = strtol(b.substr(bDash + 1).c_str(), nullptr, 10);
  return sourceEnd - sourceStart == destEnd - destStart;
}

inline bool isSshForwardSocketPath(const string& value) {
  return !value.empty() && value[0] == '/';
}

/**
 * @brief True when a tunnelized LocalForward/RemoteForward has a connect
 *        target. Listen-only forms (remote SOCKS, incomplete LocalForward)
 *        such as 1080 or 127.0.0.1:8080 are rejected. Accepts only forms that
 *        parseRangesToRequests can parse: OpenSSH port:host:hostport /
 *        bind:port:host:hostport, ET port:port / equal-length port ranges, and
 *        unix-socket pairs (or socket:port / port:socket). Socket:host:hostport
 *        is rejected.
 */
inline bool isCompleteSshForwardTunnelSpec(const string& spec) {
  if (spec.empty()) {
    return false;
  }
  const vector<string> parts = splitSshForwardSpecFields(spec);
  if (parts.size() == 2) {
    const string& a = parts[0];
    const string& b = parts[1];
    if (isSshForwardSocketPath(a)) {
      // socket:socket or socket:port — not socket:hostname
      return isSshForwardSocketPath(b) || isSshForwardPortToken(b);
    }
    if (isSshForwardSocketPath(b)) {
      // port:socket, or env-var:socket (SSH_AUTH_SOCK:/tmp/...)
      return isSshForwardPortToken(a) ||
             a.find_first_not_of("0123456789-") != string::npos;
    }
    return isValidEtStylePortPortPair(a, b);
  }
  if (parts.size() == 3) {
    // port:host:hostport only (socket:host:hostport is not supported)
    return isSshForwardPortToken(parts[0]) && isSshForwardPortToken(parts[2]);
  }
  if (parts.size() == 4) {
    // bind:port:host:hostport
    return isSshForwardPortToken(parts[1]) && isSshForwardPortToken(parts[3]);
  }
  return false;
}

/** @brief `*` and `?` match, matching OpenSSH SendEnv patterns. */
inline bool sshEnvPatternMatches(const string& pattern, const string& name) {
  size_t pi = 0;
  size_t ti = 0;
  size_t star = string::npos;
  size_t mark = 0;
  while (ti < name.size()) {
    if (pi < pattern.size() &&
        (pattern[pi] == '?' || pattern[pi] == name[ti])) {
      pi++;
      ti++;
    } else if (pi < pattern.size() && pattern[pi] == '*') {
      star = pi++;
      mark = ti;
    } else if (star != string::npos) {
      pi = star + 1;
      ti = ++mark;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && pattern[pi] == '*') {
    pi++;
  }
  return pi == pattern.size();
}

/** @brief Drop SendEnv patterns that match `pattern` (the text after '-'). */
inline void removeSendEnvPatterns(Options* options, const string& pattern) {
  vector<string> kept;
  kept.reserve(options->send_env.size());
  for (const auto& existing : options->send_env) {
    if (!sshEnvPatternMatches(pattern, existing)) {
      kept.push_back(existing);
    }
  }
  options->send_env.swap(kept);
}

/** @brief Appends @p value unless an earlier line or pass already did. */
template <typename T>
inline void add_config_value(vector<T>* values, const T& value) {
  if (std::find(values->begin(), values->end(), value) == values->end()) {
    values->push_back(value);
  }
}

inline int ssh_options_set(struct Options* options, enum ssh_options_e type,
                           const void* value) {
  const char* v;
  char *p, *q;
  long int i;
  int rc;

  if (options == NULL) {
    return -1;
  }

  switch (type) {
    case SSH_OPTIONS_HOST:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        q = strdup(static_cast<const char*>(value));
        if (q == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
        p = strchr(q, '@');

        if (options->host) SAFE_FREE(options->host);

        if (p) {
          *p = '\0';
          options->host = strdup(p + 1);
          if (options->host == NULL) {
            SAFE_FREE(q);
            CLOG(INFO, "stderr") << "error" << endl;
            return -1;
          }

          SAFE_FREE(options->username);
          options->username = strdup(q);
          SAFE_FREE(q);
          if (options->username == NULL) {
            CLOG(INFO, "stderr") << "error" << endl;
            return -1;
          }
        } else {
          options->host = q;
        }
      }
      break;
    case SSH_OPTIONS_PORT:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int* x = (int*)value;
        if (*x < 1 || *x > 65535) {
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }

        options->port = *x;
      }
      break;
    case SSH_OPTIONS_PORT_STR:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        q = strdup(v);
        if (q == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
        errno = 0;
        i = strtol(q, &p, 10);
        if (q == p || p == NULL || *p != '\0' || errno == ERANGE || i < 1 ||
            i > 65535) {
          SAFE_FREE(q);
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }
        SAFE_FREE(q);

        options->port = static_cast<unsigned int>(i);
      }
      break;
    case SSH_OPTIONS_USER:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->username);
      if (v == NULL) {
        q = ssh_get_local_username();
        if (q == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
        options->username = q;
      } else if (v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else { /* username provided */
        options->username = strdup(static_cast<const char*>(value));
        if (options->username == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_PROXYJUMP:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->ProxyJump);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else { /* ProxyJump provided */
        options->ProxyJump = strdup(static_cast<const char*>(value));
        if (options->ProxyJump == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_KNOWNHOSTS:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->knownhosts);
      if (v == NULL) {
        options->knownhosts = ssh_path_expand_escape(options, "%d/known_hosts");
        if (options->knownhosts == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      } else if (v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        options->knownhosts = strdup(v);
        if (options->knownhosts == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_TIMEOUT:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        long* x = (long*)value;
        if (*x < 0) {
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }

        options->timeout = *x & 0xffffffff;
      }
      break;
    case SSH_OPTIONS_SSH1:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int* x = (int*)value;
        if (*x < 0) {
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }

        options->ssh1 = *x;
      }
      break;
    case SSH_OPTIONS_SSH2:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int* x = (int*)value;
        if (*x < 0) {
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }

        options->ssh2 = *x & 0xffff;
      }
      break;
    case SSH_OPTIONS_STRICTHOSTKEYCHECK:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int* x = (int*)value;

        options->StrictHostKeyChecking = (*x & 0xff) > 0 ? 1 : 0;
      }
      options->StrictHostKeyChecking = *(int*)value;
      break;
    case SSH_OPTIONS_PROXYCOMMAND:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        SAFE_FREE(options->ProxyCommand);
        /* Setting the command to 'none' disables this option. */
        rc = strcasecmp(v, "none");
        if (rc != 0) {
          q = strdup(v);
          if (q == NULL) {
            return -1;
          }
          options->ProxyCommand = q;
        }
      }
      break;
    case SSH_OPTIONS_GSSAPI_SERVER_IDENTITY:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        SAFE_FREE(options->gss_server_identity);
        options->gss_server_identity = strdup(v);
        if (options->gss_server_identity == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_GSSAPI_CLIENT_IDENTITY:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        SAFE_FREE(options->gss_client_identity);
        options->gss_client_identity = strdup(v);
        if (options->gss_client_identity == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_GSSAPI_DELEGATE_CREDENTIALS:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int x = *(int*)value;

        options->gss_delegate_creds = (x & 0xff);
      }
      break;
    case SSH_OPTIONS_FORWARDAGENT:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        int x = *(int*)value;
        options->forward_agent = (x & 0xff);
      }
      break;
    case SSH_OPTIONS_IDENTITYAGENT:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        SAFE_FREE(options->identity_agent);
        options->identity_agent = strdup(v);
        if (options->identity_agent == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_LOCALFORWARD:
    case SSH_OPTIONS_REMOTEFORWARD: {
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      }
      string spec = sshForwardArgumentsToTunnelSpec(v);
      if (!isCompleteSshForwardTunnelSpec(spec)) {
        LOG(INFO) << "forward requires a listen address and a target: " << v;
        return -1;
      }
      add_config_value(type == SSH_OPTIONS_LOCALFORWARD
                           ? &options->local_forwards
                           : &options->remote_forwards,
                       spec);
      break;
    }
    case SSH_OPTIONS_DYNAMICFORWARD: {
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      }
      string spec = normalizeSshListenToken(v);
      if (spec.empty()) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      }
      try {
        et::parseDynamicForwardArg(spec);
      } catch (const et::TunnelParseException&) {
        LOG(INFO) << "invalid DynamicForward listen spec: " << v;
        return -1;
      }
      add_config_value(&options->dynamic_forwards, spec);
      break;
    }
    case SSH_OPTIONS_SENDENV: {
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0' || strchr(v, '=') != NULL) {
        LOG(INFO) << "Invalid SendEnv name";
        return -1;
      }
      if (v[0] == '-') {
        if (v[1] == '\0') {
          LOG(INFO) << "Invalid SendEnv name";
          return -1;
        }
        removeSendEnvPatterns(options, v + 1);
      } else {
        add_config_value(&options->send_env, string(v));
      }
      break;
    }
    case SSH_OPTIONS_SETENV:
      v = static_cast<const char*>(value);
      if (v == NULL || v[0] == '\0') {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        char* setenv_entry = strdup(v);
        if (setenv_entry == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }

        char* eq_pos = strchr(setenv_entry, '=');
        if (eq_pos) {
          *eq_pos = '\0';
          add_config_value(&options->env_vars,
                           pair<string, string>(setenv_entry, eq_pos + 1));
        }

        SAFE_FREE(setenv_entry);
      }
      break;
    case SSH_OPTIONS_SERVERALIVEINTERVAL:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        long* x = (long*)value;
        if (*x < 0) {
          CLOG(INFO, "stderr") << "invalid error" << endl;
          return -1;
        }
        options->server_alive_interval = *x & 0xffffffff;
      }
      break;
    case SSH_OPTIONS_CLEARALLFORWARDINGS:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        options->clear_all_forwardings = (*(int*)value) ? 1 : 0;
      }
      break;
    case SSH_OPTIONS_EXITONFORWARDFAILURE:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        options->exit_on_forward_failure = (*(int*)value) ? 1 : 0;
      }
      break;
    case SSH_OPTIONS_BATCHMODE:
      if (value == NULL) {
        CLOG(INFO, "stderr") << "invalid error" << endl;
        return -1;
      } else {
        options->batch_mode = (*(int*)value) ? 1 : 0;
      }
      break;
    case SSH_OPTIONS_REMOTECOMMAND:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->remote_command);
      if (v == NULL || v[0] == '\0') {
        options->remote_command = NULL;
      } else {
        options->remote_command = strdup(v);
        if (options->remote_command == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_CONTROLMASTER:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->control_master);
      if (v == NULL || v[0] == '\0') {
        options->control_master = NULL;
      } else {
        options->control_master = strdup(v);
        if (options->control_master == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_CONTROLPATH:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->control_path);
      if (v == NULL || v[0] == '\0') {
        options->control_path = NULL;
      } else {
        options->control_path = strdup(v);
        if (options->control_path == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;
    case SSH_OPTIONS_CONTROLPERSIST:
      v = static_cast<const char*>(value);
      SAFE_FREE(options->control_persist);
      if (v == NULL || v[0] == '\0') {
        options->control_persist = NULL;
      } else {
        options->control_persist = strdup(v);
        if (options->control_persist == NULL) {
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
      }
      break;

    default:
      CLOG(INFO, "stderr") << "Unknown ssh option" << endl;
      return -1;
      break;
  }

  return 0;
}

static char* ssh_config_get_cmd(char** str) {
  char* c;
  char* r;

  /* Ignore leading spaces */
  for (c = *str; *c; c++) {
    if (!isblank(*c)) {
      break;
    }
  }

  if (*c == '\"') {
    for (r = ++c; *c; c++) {
      if (*c == '\"') {
        *c = '\0';
        goto out;
      }
    }
  }

  for (r = c; *c; c++) {
    if (*c == '\n') {
      *c = '\0';
      goto out;
    }
  }

out:
  *str = c + 1;

  return r;
}

static char* ssh_config_get_token(char** str) {
  char* c;
  bool had_equal = false;
  char* r = NULL;

  /* Ignore leading spaces */
  for (c = *str; *c; c++) {
    if (!isblank(*c)) {
      break;
    }
  }

  /* If we start with quote, return the whole quoted block */
  if (*c == '\"') {
    for (r = ++c; *c; c++) {
      if (*c == '\"' || *c == '\n') {
        *c = '\0';
        c++;
        break;
      }
      /* XXX Unmatched quotes extend to the end of line */
    }
  } else {
    /* Otherwise terminate on space, equal or newline */
    for (r = c; *c; c++) {
      if (*c == '\0') {
        goto out;
      } else if (isblank(*c) || *c == '=' || *c == '\n') {
        had_equal = (*c == '=');
        *c = '\0';
        c++;
        break;
      }
    }
  }

  /* Skip any other remaining whitespace */
  while (isblank(*c) || *c == '\n' || (!had_equal && *c == '=')) {
    if (*c == '=') {
      had_equal = true;
    }
    c++;
  }
out:
  *str = c;
  return r;
}

static long ssh_config_get_time(char** str, long notfound) {
  char* p;

  p = ssh_config_get_token(str);
  if (p && *p) {
    return et::parseTimeString(p, notfound);
  }

  return notfound;
}

static const char* ssh_config_get_str_tok(char** str, const char* def) {
  char* p;

  p = ssh_config_get_token(str);
  if (p && *p) {
    return p;
  }

  return def;
}

static int ssh_config_get_yesno(char** str, int notfound) {
  const char* p;

  p = ssh_config_get_str_tok(str, NULL);
  if (p == NULL) {
    return notfound;
  }

  if (strncasecmp(p, "yes", 3) == 0) {
    return 1;
  } else if (strncasecmp(p, "no", 2) == 0) {
    return 0;
  }

  return notfound;
}

static void local_parse_file(const char* targethost, struct Options* options,
                             const char* filename, int* parsing, int seen[]) {
  string line;
  std::string fileDir = fs::path(filename).parent_path().string();
  if (fileDir.empty()) fileDir = ".";

  unsigned int count = 0;

  ifstream infile(filename);
  if (!infile.good()) {
    LOG(INFO) << filename << " not found";
    return;
  }

  while (std::getline(infile, line)) {
    count++;
    if (ssh_config_parse_line(targethost, options, line.c_str(), count, parsing,
                              seen, fileDir.c_str()) < 0) {
      infile.close();
      return;
    }
  }
  infile.close();
  return;
}

static std::string resolveIncludePath(const std::string& includePath,
                                      const std::string& fileDir) {
  const fs::path path(includePath);
  if (path.is_absolute() || path.has_root_directory()) {
    return path.lexically_normal().generic_string();
  }
  return (fs::path(fileDir) / path).lexically_normal().generic_string();
}

/**
 * @brief Expands the percent tokens of a "Match exec" command.
 *
 * Returns nullopt for a token et has no value for.
 */
static optional<string> expand_match_exec(const string& command,
                                          const struct Options* options,
                                          const string& original_host,
                                          const string& host,
                                          const string& local_user) {
  string expanded;
  for (size_t i = 0; i < command.size(); i++) {
    if (command[i] != '%') {
      expanded += command[i];
      continue;
    }
    i++;
    switch (i < command.size() ? command[i] : '\0') {
      case '%':
        expanded += '%';
        break;
      case 'h':
      case 'k': /* HostKeyAlias is not parsed, its default is the host */
        expanded += host;
        break;
      case 'n':
        expanded += original_host;
        break;
      case 'p':
        expanded += to_string(options->port ? options->port : 22);
        break;
      case 'r':
        expanded += options->username ? options->username : local_user;
        break;
      case 'u':
        expanded += local_user;
        break;
      case 'd': {
        char* home = ssh_get_user_home_dir();
        expanded += home ? home : "";
        SAFE_FREE(home);
        break;
      }
#ifndef WIN32
      case 'i':
        expanded += to_string(getuid());
        break;
#endif
      case 'l':
      case 'L': {
        char name[NI_MAXHOST] = "";
        if (gethostname(name, sizeof(name) - 1) != 0) {
          return nullopt;
        }
        const string local_host = name;
        expanded += command[i] == 'l'
                        ? local_host
                        : local_host.substr(0, local_host.find('.'));
        break;
      }
      default:
        return nullopt;
    }
  }
  return expanded;
}

/**
 * @brief Decides whether a Match line applies, like OpenSSH's match_cfg_line().
 *
 * Every criterion has to hold. The command of an "exec" criterion only runs
 * when the criteria in front of it hold. "final" asks for the second pass, the
 * only one where it holds. Criteria that et cannot evaluate leave the block
 * out, whether negated or not.
 */
static bool match_line_applies(struct Options* options, const char* targethost,
                               const string& line) {
  const vector<string> words = split_config_words(line);
  const string original_host = targethost ? targethost : "";
  const string host = options->host ? options->host : original_host;
  char* local_name = ssh_get_local_username();
  const string local_user = local_name ? local_name : "";
  SAFE_FREE(local_name);

  auto matches = [](const string& value, const string& patterns,
                    bool ignore_case) {
    char* lower = ssh_lowercase(value.c_str());
    const int result = match_pattern_list(
        ignore_case ? lower : value.c_str(), patterns.c_str(),
        static_cast<unsigned int>(patterns.size()), ignore_case);
    SAFE_FREE(lower);
    return result == 1;
  };

  bool applies = !words.empty();
  for (size_t i = 0; i < words.size(); i++) {
    string criterion = words[i];
    const bool negated = criterion[0] == '!';
    if (negated) {
      criterion.erase(0, 1);
    }
    /* The argument is the next word, or follows an equals sign */
    optional<string> argument;
    const size_t equals = criterion.find('=');
    if (equals != string::npos) {
      argument = criterion.substr(equals + 1);
      criterion.resize(equals);
    }
    const char* name = criterion.c_str();

    bool holds;
    if (strcasecmp(name, "all") == 0) {
      holds = true;
    } else if (strcasecmp(name, "canonical") == 0 ||
               strcasecmp(name, "final") == 0) {
      holds = options->final_pass;
      if (strcasecmp(name, "final") == 0 && !negated) {
        options->want_final_pass = true;
      }
    } else {
      if (!argument && i + 1 < words.size()) {
        argument = words[++i];
      }
      if (!argument || argument->empty()) {
        LOG(INFO) << "missing argument for Match " << criterion << ", ignored";
        return false;
      }
      if (strcasecmp(name, "host") == 0) {
        holds = matches(host, *argument, true);
      } else if (strcasecmp(name, "originalhost") == 0) {
        holds = matches(original_host, *argument, true);
      } else if (strcasecmp(name, "user") == 0) {
        holds = matches(options->username ? options->username : local_user,
                        *argument, false);
      } else if (strcasecmp(name, "localuser") == 0) {
        holds = matches(local_user, *argument, false);
      } else if (strcasecmp(name, "exec") == 0) {
        const optional<string> command = expand_match_exec(
            *argument, options, original_host, host, local_user);
        if (!command) {
          LOG(INFO) << "unsupported token in Match exec " << *argument
                    << ", ignored";
          return false;
        }
        holds = applies && et::RunShellCommand(*command) == 0;
      } else {
        LOG(INFO) << "unsupported Match criterion: " << criterion
                  << ", ignored";
        return false;
      }
    }
    applies = applies && holds != negated;
  }
  return applies;
}

static int ssh_config_parse_line(const char* targethost,
                                 struct Options* options, const char* line,
                                 unsigned int count, int* parsing, int seen[],
                                 const char* fileDir) {
  enum ssh_config_opcode_e opcode;
  const char* p;
  char *s, *x;
  char* keyword;
  char* lowertargethost;
  int len;
  int i;

  x = s = strdup(line);
  if (s == NULL) {
    CLOG(INFO, "stderr") << "error reading file" << endl;
    return -1;
  }

  /* Remove trailing spaces */
  for (len = int(strlen(s)) - 1; len > 0; len--) {
    if (!isspace(s[len])) {
      break;
    }
    s[len] = '\0';
  }

  keyword = ssh_config_get_token(&s);
  if (keyword == NULL || *keyword == '#' || *keyword == '\0' ||
      *keyword == '\n') {
    SAFE_FREE(x);
    return 0;
  }

  opcode = ssh_config_get_opcode(keyword);
  if (*parsing == 1 && opcode != SOC_HOST && opcode != SOC_MATCH &&
      opcode != SOC_UNSUPPORTED && opcode != SOC_INCLUDE &&
      opcode != SOC_LOCALFORWARD && opcode != SOC_REMOTEFORWARD &&
      opcode != SOC_DYNAMICFORWARD && opcode != SOC_SENDENV &&
      opcode != SOC_SETENV) {
    if (seen[opcode] != 0) {
      SAFE_FREE(x);
      return 0;
    }
    seen[opcode] = 1;
  }

  switch (opcode) {
    case SOC_INCLUDE: /* recursive include of other files */

      p = ssh_config_get_str_tok(&s, NULL);
      if (p) {
        char* filename = ssh_path_expand_tilde(p);
        if (filename) {
          const std::string resolved = resolveIncludePath(filename, fileDir);
          if (strchr(filename, '*') || strchr(filename, '?')) {
            std::string dir = fs::path(resolved).parent_path().string();
            std::string pattern = fs::path(resolved).filename().string();
            std::regex pattern_regex(std::regex_replace(
                std::regex_replace(pattern, std::regex(R"(\.)"), R"(\.)"),
                std::regex(R"(\*)"), ".*"));
            std::error_code ec;
            std::vector<fs::path> matches;
            for (fs::directory_iterator it(dir.empty() ? "." : dir, ec), end;
                 !ec && it != end; it.increment(ec)) {
              if (std::regex_match(it->path().filename().string(),
                                   pattern_regex)) {
                matches.push_back(it->path());
              }
            }
            // Match OpenSSH's sorted glob(3) order; first-seen keywords win.
            std::sort(matches.begin(), matches.end());
            for (const auto& match : matches) {
              local_parse_file(targethost, options, match.string().c_str(),
                               parsing, seen);
            }
          } else {
            local_parse_file(targethost, options, resolved.c_str(), parsing,
                             seen);
          }
        }
        SAFE_FREE(filename);
      }
      break;
    case SOC_HOST: {
      int ok = 0;

      *parsing = 0;
      lowertargethost = targethost ? ssh_lowercase(targethost) : NULL;
      for (p = ssh_config_get_str_tok(&s, NULL); p != NULL && p[0] != '\0';
           p = ssh_config_get_str_tok(&s, NULL)) {
        if (ok >= 0) {
          ok = match_hostname(lowertargethost, p, strlen(p));
          if (ok < 0) {
            *parsing = 0;
          } else if (ok > 0) {
            *parsing = 1;
          }
        }
      }
      SAFE_FREE(lowertargethost);
      break;
    }
    case SOC_HOSTNAME:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        char* z = ssh_path_expand_escape(options, p);
        if (z == NULL) {
          z = strdup(p);
        }
        ssh_options_set(options, SSH_OPTIONS_HOST, z);
        free(z);
      }
      break;
    case SOC_MATCH:
      *parsing = match_line_applies(options, targethost, s) ? 1 : 0;
      break;
    case SOC_PORT:
      if (options->port == 0) {
        p = ssh_config_get_str_tok(&s, NULL);
        if (p && *parsing) {
          ssh_options_set(options, SSH_OPTIONS_PORT_STR, p);
        }
      }
      break;
    case SOC_USERNAME:
      if (options->username == NULL) {
        p = ssh_config_get_str_tok(&s, NULL);
        if (p && *parsing) {
          ssh_options_set(options, SSH_OPTIONS_USER, p);
        }
      }
      break;
    case SOC_PROXYJUMP:
      if (options->ProxyJump == NULL) {
        p = ssh_config_get_str_tok(&s, NULL);
        if (p && *parsing) {
          ssh_options_set(options, SSH_OPTIONS_PROXYJUMP, p);
        }
      }
      break;
    case SOC_PROTOCOL:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        char *a, *b;
        b = strdup(p);
        if (b == NULL) {
          SAFE_FREE(x);
          CLOG(INFO, "stderr") << "error" << endl;
          return -1;
        }
        i = 0;
        ssh_options_set(options, SSH_OPTIONS_SSH1, &i);
        ssh_options_set(options, SSH_OPTIONS_SSH2, &i);

        for (a = strtok(b, ","); a; a = strtok(NULL, ",")) {
          switch (atoi(a)) {
            case 1:
              i = 1;
              ssh_options_set(options, SSH_OPTIONS_SSH1, &i);
              break;
            case 2:
              i = 1;
              ssh_options_set(options, SSH_OPTIONS_SSH2, &i);
              break;
            default:
              break;
          }
        }
        SAFE_FREE(b);
      }
      break;
    case SOC_TIMEOUT: {
      // SSH_OPTIONS_TIMEOUT is documented as `long` and the handler casts
      // value to `long *`. Passing `int *` made the handler read 8 bytes
      // from a 4-byte slot on LP64 (arm64 macOS, x86_64 Linux), so
      // uninitialized upper bits could flip the sign and trigger a bogus
      // "invalid error" message. See issue #737.
      long timeout = ssh_config_get_time(&s, -1);
      if (timeout >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_TIMEOUT, &timeout);
      }
      break;
    }
    case SOC_STRICTHOSTKEYCHECK:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_STRICTHOSTKEYCHECK, &i);
      }
      break;
    case SOC_KNOWNHOSTS:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_KNOWNHOSTS, p);
      }
      break;
    case SOC_PROXYCOMMAND:
      p = ssh_config_get_cmd(&s);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_PROXYCOMMAND, p);
      }
      break;
    case SOC_GSSAPISERVERIDENTITY:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_GSSAPI_SERVER_IDENTITY, p);
      }
      break;
    case SOC_GSSAPICLIENTIDENTITY:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_GSSAPI_CLIENT_IDENTITY, p);
      }
      break;
    case SOC_GSSAPIDELEGATECREDENTIALS:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_GSSAPI_DELEGATE_CREDENTIALS, &i);
      }
      break;
    case SOC_FORWARDAGENT:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_FORWARDAGENT, &i);
      }
      break;
    case SOC_IDENTITYAGENT:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        char* filename = ssh_path_expand_tilde(p);
        if (filename) {
          ssh_options_set(options, SSH_OPTIONS_IDENTITYAGENT, filename);
        }
        SAFE_FREE(filename);
      }
      break;
    case SOC_LOCALFORWARD:
    case SOC_REMOTEFORWARD:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        const char* remote_part = ssh_config_get_str_tok(&s, NULL);
        if (remote_part) {
          string forward_str = string(p) + " " + remote_part;
          ssh_options_set(options,
                          opcode == SOC_LOCALFORWARD
                              ? SSH_OPTIONS_LOCALFORWARD
                              : SSH_OPTIONS_REMOTEFORWARD,
                          forward_str.c_str());
        } else if (opcode == SOC_REMOTEFORWARD) {
          LOG(INFO) << "RemoteForward " << p
                    << " has no target; remote dynamic forward is not "
                       "supported, ignored";
        } else {
          LOG(INFO) << "LocalForward " << p << " is missing a target, ignored";
        }
      }
      break;
    case SOC_DYNAMICFORWARD:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_DYNAMICFORWARD, p);
      }
      break;
    case SOC_SENDENV:
      while ((p = ssh_config_get_str_tok(&s, NULL)) != NULL) {
        if (*parsing) {
          ssh_options_set(options, SSH_OPTIONS_SENDENV, p);
        }
      }
      break;
    case SOC_SETENV:
      // NAME=VALUE must stay one token. The generic tokenizer treats '=' as a
      // delimiter, which would keep only the name.
      if (*parsing && s != nullptr) {
        for (const string& assignment : split_config_words(s)) {
          ssh_options_set(options, SSH_OPTIONS_SETENV, assignment.c_str());
        }
      }
      break;
    case SOC_SERVERALIVEINTERVAL: {
      long interval = ssh_config_get_time(&s, -1);
      if (interval >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_SERVERALIVEINTERVAL, &interval);
      }
      break;
    }
    case SOC_CLEARALLFORWARDINGS:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_CLEARALLFORWARDINGS, &i);
      }
      break;
    case SOC_EXITONFORWARDFAILURE:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_EXITONFORWARDFAILURE, &i);
      }
      break;
    case SOC_BATCHMODE:
      i = ssh_config_get_yesno(&s, -1);
      if (i >= 0 && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_BATCHMODE, &i);
      }
      break;
    case SOC_REMOTECOMMAND:
      p = ssh_config_get_cmd(&s);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_REMOTECOMMAND, p);
      }
      break;
    case SOC_CONTROLMASTER:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_CONTROLMASTER, p);
      }
      break;
    case SOC_CONTROLPATH:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_CONTROLPATH, p);
      }
      break;
    case SOC_CONTROLPERSIST:
      p = ssh_config_get_str_tok(&s, NULL);
      if (p && *parsing) {
        ssh_options_set(options, SSH_OPTIONS_CONTROLPERSIST, p);
      }
      break;
    case SOC_UNSUPPORTED:
      LOG(INFO) << "unsupported config line: " << string(line) << ", ignored";
      break;
    default:
      CLOG(INFO, "stderr") << "parse error" << endl;
      SAFE_FREE(x);
      return -1;
      break;
  }

  SAFE_FREE(x);
  return 0;
}

inline int parse_ssh_config_file(const char* targethost,
                                 struct Options* options, string filename,
                                 int* seen_inout = nullptr) {
  string line;
  unsigned int count = 0;
  int parsing;
  int local_seen[SOC_END - SOC_UNSUPPORTED] = {0};
  int* seen = seen_inout != nullptr ? seen_inout : local_seen;

  char* expandedFilename = ssh_path_expand_tilde(filename.c_str());
  if (!expandedFilename) {
    LOG(INFO) << filename << " was invalid";
    return 0;
  }

  std::string fileDir =
      fs::path(expandedFilename ? expandedFilename : filename.c_str())
          .parent_path()
          .string();
  if (fileDir.empty()) fileDir = ".";
  ifstream infile(expandedFilename);
  free(expandedFilename);
  if (!infile.good()) {
    LOG(INFO) << filename << " not found";
    return 0;
  }

  parsing = 1;

  while (std::getline(infile, line)) {
    count++;
    if (ssh_config_parse_line(targethost, options, line.c_str(), count,
                              &parsing, seen, fileDir.c_str()) < 0) {
      infile.close();
      return -1;
    }
  }
  infile.close();
  return 0;
}

/**
 * @brief Reads the configuration files in order of precedence, twice when a
 * "Match final" block asks for it. The first value of a keyword wins.
 */
inline void parse_ssh_config_files(const char* targethost,
                                   struct Options* options,
                                   const vector<string>& filenames) {
  int seen[SOC_END - SOC_UNSUPPORTED] = {0};
  for (const string& filename : filenames) {
    parse_ssh_config_file(targethost, options, filename, seen);
  }
  if (options->want_final_pass) {
    options->final_pass = true;
    for (const string& filename : filenames) {
      parse_ssh_config_file(targethost, options, filename, seen);
    }
  }
}
