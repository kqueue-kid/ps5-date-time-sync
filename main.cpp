/*
 * PS5 Date/Time Sync by Deckerr97
 * Copyright (C) 2026 Deckerr97
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.  See the LICENSE file for details.
 *
 * One-shot payload for consoles whose RTC/CMOS backup battery no longer
 * retains the clock across a full power-off.  It obtains UTC from SNTP,
 * corrects for half of the measured round-trip time, sets the system clock,
 * and exits after reporting the result through the notification center.
 *
 * Modified in 2026 by kqueue-kid: after the system clock is set, the same
 * time is also given to the console's network clock; the servers can be
 * chosen in an ntp.conf.
 */

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

extern "C" {
int sceNetInit();
int sceNetPoolCreate(const char*, int, int);
int sceNetPoolDestroy(int);

struct NotifyRequest {
  char useless[45];
  char message[3075];
};

int sceKernelSendNotificationRequest(int device, NotifyRequest* request,
                                     size_t size, int unused);

// Keep the payload independent of feature-test macros in the SDK's FreeBSD
// headers.  These symbols are provided by libkernel and the SDK's libc.
int gettimeofday(struct timeval*, struct timezone*);
int settimeofday(const struct timeval*, const struct timezone*);
void arc4random_buf(void*, size_t);
}

namespace {

// kqueue-kid's build on top of Deckerr97's v1.1.0 ("-kk.N" marks it).
constexpr const char* kVersion = "1.1.0-kk.1";
constexpr const char* kCredit = "by Deckerr97, mod by kqueue-kid";

constexpr uint16_t kNtpPort = 123;
constexpr size_t kNtpPacketSize = 48;
constexpr size_t kMaxNtpResponseSize = 512;
constexpr size_t kNtpRootDelayOffset = 4;
constexpr size_t kNtpRootDispersionOffset = 8;
constexpr size_t kNtpReferenceIdOffset = 12;
constexpr size_t kNtpReferenceTimestampOffset = 16;
constexpr size_t kNtpOriginateTimestampOffset = 24;
constexpr size_t kNtpTransmitTimestampOffset = 40;
constexpr size_t kNtpTimestampSize = 8;
constexpr uint8_t kNtpVersion = 4;
constexpr uint8_t kNtpOldestAcceptedVersion = 3;
constexpr uint8_t kNtpClientMode = 3;
constexpr uint8_t kNtpServerMode = 4;
constexpr uint8_t kNtpClientFlags = (kNtpVersion << 3) | kNtpClientMode;
constexpr int kNetworkPoolSize = 64 * 1024;
constexpr int64_t kSocketTimeoutMicroseconds = 3 * 1000000LL;
constexpr int kAttemptsPerServer = 2;
constexpr size_t kMaxAddressesPerServer = 4;
constexpr unsigned int kRetryDelaySeconds = 1;
constexpr int64_t kMaxClockVerificationDeltaMicroseconds = 2 * 1000000LL;
// Same limit as systemd-timesyncd: a server whose own estimated error is
// this large is broken or badly misconfigured.
constexpr int64_t kMaxRootDistanceMicroseconds = 5 * 1000000LL;

// What became of the console's second clock (see synchronize_network_clock);
// shown as the notification's second line.
const char* g_network_clock_status = "network clock: not attempted";

// NTP timestamps count from 1900-01-01; Unix timestamps count from
// 1970-01-01.
constexpr uint32_t kNtpToUnixEpoch = 2208988800U;
constexpr int64_t kMinimumUnixTime = 946684800LL;       // 2000-01-01
constexpr int64_t kMaximumUnixTime = 4102444800LL;      // 2100-01-01

const char* const kNtpServers[] = {
    // Cloudflare publishes these anycast addresses for clients that cannot
    // resolve time.cloudflare.com. Keep them first so clock recovery does
    // not depend on working DNS.
    "162.159.200.1",
    "162.159.200.123",
    "time.cloudflare.com",
    "pool.ntp.org",
    "time.google.com",
};

// The user can choose other servers in an ntp.conf. The first of these files
// that names at least one server replaces kNtpServers; otherwise the list
// above is used. Only `server <host>` and `pool <host>` lines are read (the
// rest of such a line and every other directive are ignored), so a file
// written for ntpd, chrony or OpenNTPD works as it is. The first path follows
// the scene's habit of one folder per payload under /data; the second is the
// etc of a Unix-like userland rooted at /data/jb.
const char* const kConfigPaths[] = {
    "/data/ps5-date-time-sync/ntp.conf",
    "/data/jb/etc/ntp.conf",
};
constexpr size_t kMaxServers = 8;
constexpr size_t kMaxHostnameLength = 253;
constexpr size_t kMaxConfigLineLength = 512;
constexpr size_t kMaxConfigLines = 1000;
static_assert(sizeof(kNtpServers) / sizeof(kNtpServers[0]) <= kMaxServers,
              "the built-in servers must fit in a ServerList");

struct ServerList {
  char names[kMaxServers][kMaxHostnameLength + 1];
  const char* entries[kMaxServers];
  size_t count;
};

enum class QueryResult {
  kSuccess,
  // Transient failure: another attempt may succeed.
  kRetry,
  // The server refused service or reported that it is unusable.
  kSkipServer,
};

enum class SyncResult {
  kSynchronized,
  kNetworkError,
  // At least one server was asked, and none gave a valid answer.
  kNoResponse,
  // No server name gave an address, so none was asked.
  kNoServerFound,
  kClockError,
};

struct NtpSample {
  // Server time, corrected for half the round trip, at the moment the
  // response was received.
  int64_t unix_microseconds;
  // CLOCK_MONOTONIC reading taken when the response was received.
  int64_t received_monotonic_microseconds;
};

__attribute__((format(printf, 1, 2))) void log_message(const char* format,
                                                       ...) {
  char line[768] = {};
  va_list arguments;
  va_start(arguments, format);
  int written = vsnprintf(line, sizeof(line), format, arguments);
  va_end(arguments);
  if (written <= 0) {
    return;
  }

  size_t length = static_cast<size_t>(written);
  if (length >= sizeof(line)) {
    length = sizeof(line) - 1;
  }
  fwrite(line, 1, length, stdout);
  fflush(stdout);
}

void notify_user(SyncResult result, const char* time_text) {
  const char* status = "Time sync failed";
  switch (result) {
    case SyncResult::kSynchronized:
      status = "Time synced";
      break;
    case SyncResult::kNetworkError:
      status = "Time sync failed: network unavailable";
      break;
    case SyncResult::kNoResponse:
      status = "Time sync failed: no NTP server answered";
      break;
    case SyncResult::kNoServerFound:
      status = "Time sync failed: no NTP server name could be resolved";
      break;
    case SyncResult::kClockError:
      status = "Time sync failed: the clock could not be set";
      break;
  }

  NotifyRequest request = {};
  if (result == SyncResult::kSynchronized && time_text && time_text[0]) {
    snprintf(request.message, sizeof(request.message),
             "%s: %s\n%s\nPS5 time & date sync v%s %s", status, time_text,
             g_network_clock_status, kVersion, kCredit);
  } else {
    snprintf(request.message, sizeof(request.message),
             "%s\n%s\nPS5 time & date sync v%s %s", status,
             g_network_clock_status, kVersion, kCredit);
  }
  int rc = sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
  log_message("[notification] rc=%d: %s\n", rc, request.message);
}

class NetworkSession {
 public:
  NetworkSession() = default;
  NetworkSession(const NetworkSession&) = delete;
  NetworkSession& operator=(const NetworkSession&) = delete;

  ~NetworkSession() {
    if (pool_id_ >= 0) {
      int result = sceNetPoolDestroy(pool_id_);
      log_message("sceNetPoolDestroy rc=%d\n", result);
    }
  }

  bool initialize() {
    int result = sceNetInit();
    if (result != 0) {
      log_message("sceNetInit failed: rc=%d\n", result);
      return false;
    }

    pool_id_ = sceNetPoolCreate("ps5-date-time-sync", kNetworkPoolSize, 0);
    if (pool_id_ < 0) {
      log_message("sceNetPoolCreate failed: rc=%d\n", pool_id_);
      return false;
    }
    return true;
  }

 private:
  int pool_id_ = -1;
};

bool monotonic_microseconds(int64_t* output) {
  if (!output) {
    return false;
  }

  struct timespec value = {};
  if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
    log_message("clock_gettime(CLOCK_MONOTONIC) failed: errno=%d\n", errno);
    return false;
  }

  *output = static_cast<int64_t>(value.tv_sec) * 1000000LL +
            static_cast<int64_t>(value.tv_nsec / 1000);
  return true;
}

uint32_t read_big_endian_u32(const uint8_t* bytes) {
  return (static_cast<uint32_t>(bytes[0]) << 24) |
         (static_cast<uint32_t>(bytes[1]) << 16) |
         (static_cast<uint32_t>(bytes[2]) << 8) |
         static_cast<uint32_t>(bytes[3]);
}

// Converts an NTP short-format (16.16 fixed point) value to microseconds.
int64_t ntp_short_to_microseconds(const uint8_t* bytes) {
  return static_cast<int64_t>(
      (static_cast<uint64_t>(read_big_endian_u32(bytes)) * 1000000ULL) >> 16);
}

void write_request_nonce(uint8_t* packet) {
  // The server copies the request's Transmit Timestamp into its Originate
  // Timestamp, which is what ties a response to this exact request.  Use
  // random bytes instead of the local clock: on a console whose clock has
  // just reset, the clock value is easy to guess, and sending it to the
  // server serves no purpose.
  uint8_t* nonce = packet + kNtpTransmitTimestampOffset;
  arc4random_buf(nonce, kNtpTimestampSize);
  // Never send an all-zero value; servers treat it as "no timestamp".
  nonce[kNtpTimestampSize - 1] |= 1;
}

bool set_socket_timeout(int socket_fd, int option, int64_t microseconds) {
  struct timeval timeout = {};
  timeout.tv_sec = static_cast<time_t>(microseconds / 1000000LL);
  timeout.tv_usec = static_cast<suseconds_t>(microseconds % 1000000LL);
  if (setsockopt(socket_fd, SOL_SOCKET, option, &timeout, sizeof(timeout)) !=
      0) {
    log_message("%s could not be set: errno=%d\n",
                option == SO_RCVTIMEO ? "SO_RCVTIMEO" : "SO_SNDTIMEO", errno);
    return false;
  }
  return true;
}

// Fills `addresses` with up to `capacity` IPv4 endpoints for `hostname`.
size_t resolve_server(const char* hostname, struct sockaddr_in* addresses,
                      size_t capacity) {
  if (!hostname || !addresses || capacity == 0) {
    return 0;
  }

  struct sockaddr_in numeric = {};
  int numeric_result = inet_pton(AF_INET, hostname, &numeric.sin_addr);
  if (numeric_result == 1) {
    numeric.sin_family = AF_INET;
    numeric.sin_port = htons(kNtpPort);
    addresses[0] = numeric;
    return 1;
  }
  if (numeric_result < 0) {
    log_message("IPv4 address parsing failed for %s: errno=%d\n", hostname,
                errno);
    return 0;
  }

  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;

  struct addrinfo* results = nullptr;
  int result = getaddrinfo(hostname, nullptr, &hints, &results);
  if (result != 0) {
    log_message("DNS lookup failed for %s: %s\n", hostname,
                gai_strerror(result));
    return 0;
  }

  size_t count = 0;
  for (struct addrinfo* current = results; current && count < capacity;
       current = current->ai_next) {
    if (!current->ai_addr || current->ai_addrlen < sizeof(struct sockaddr_in)) {
      continue;
    }

    struct sockaddr_in candidate = {};
    memcpy(&candidate, current->ai_addr, sizeof(struct sockaddr_in));
    if (candidate.sin_addr.s_addr == htonl(INADDR_ANY)) {
      // The SDK's getaddrinfo can report success with 0.0.0.0 when the
      // lookup failed; asking it would only wait out the timeout.
      log_message("DNS lookup for %s gave 0.0.0.0; ignored\n", hostname);
      continue;
    }
    candidate.sin_port = htons(kNtpPort);
    addresses[count] = candidate;
    ++count;
  }

  freeaddrinfo(results);
  if (count == 0) {
    log_message("DNS lookup for %s returned no IPv4 address\n", hostname);
  }
  return count;
}

QueryResult parse_response(const uint8_t* response, int64_t round_trip,
                           int64_t received_monotonic, NtpSample* output) {
  uint8_t flags = response[0];
  uint8_t leap_indicator = flags >> 6;
  uint8_t version = (flags >> 3) & 0x07;
  uint8_t mode = flags & 0x07;
  uint8_t stratum = response[1];

  if (stratum == 0) {
    // Kiss-o'-Death: the reference ID carries a four-letter code such as
    // RATE or DENY, and the server asks not to be queried again for now.
    char code[5] = {};
    memcpy(code, response + kNtpReferenceIdOffset, 4);
    for (char& character : code) {
      if (character && (character < 0x20 || character > 0x7e)) {
        character = '?';
      }
    }
    log_message("server sent Kiss-o'-Death \"%s\"; skipping it\n", code);
    return QueryResult::kSkipServer;
  }
  if (leap_indicator == 3 || mode != kNtpServerMode ||
      version < kNtpOldestAcceptedVersion || version > kNtpVersion ||
      stratum >= 16) {
    log_message("invalid NTP response: LI=%u version=%u mode=%u stratum=%u\n",
                static_cast<unsigned int>(leap_indicator),
                static_cast<unsigned int>(version),
                static_cast<unsigned int>(mode),
                static_cast<unsigned int>(stratum));
    return QueryResult::kSkipServer;
  }

  int64_t root_distance =
      ntp_short_to_microseconds(response + kNtpRootDelayOffset) / 2 +
      ntp_short_to_microseconds(response + kNtpRootDispersionOffset);
  if (root_distance > kMaxRootDistanceMicroseconds) {
    log_message("NTP server root distance is too large: %lld microseconds\n",
                static_cast<long long>(root_distance));
    return QueryResult::kSkipServer;
  }

  if (read_big_endian_u32(response + kNtpReferenceTimestampOffset) == 0 &&
      read_big_endian_u32(response + kNtpReferenceTimestampOffset + 4) == 0) {
    log_message("NTP server has never been synchronized\n");
    return QueryResult::kSkipServer;
  }

  uint32_t ntp_seconds =
      read_big_endian_u32(response + kNtpTransmitTimestampOffset);
  uint32_t ntp_fraction =
      read_big_endian_u32(response + kNtpTransmitTimestampOffset + 4);
  if (ntp_seconds == 0 && ntp_fraction == 0) {
    log_message("NTP response has an empty transmit timestamp\n");
    return QueryResult::kRetry;
  }

  // NTP's seconds field wrapped in 2036.  A value below the Unix-epoch
  // offset is therefore treated as the beginning of the next NTP era.
  uint64_t full_ntp_seconds = ntp_seconds;
  if (full_ntp_seconds < kNtpToUnixEpoch) {
    full_ntp_seconds += (1ULL << 32);
  }
  int64_t unix_seconds = static_cast<int64_t>(
      full_ntp_seconds - static_cast<uint64_t>(kNtpToUnixEpoch));
  if (unix_seconds < kMinimumUnixTime || unix_seconds > kMaximumUnixTime) {
    log_message("NTP response is outside the accepted date range: %lld\n",
                static_cast<long long>(unix_seconds));
    return QueryResult::kSkipServer;
  }

  int64_t microseconds =
      static_cast<int64_t>((static_cast<uint64_t>(ntp_fraction) * 1000000ULL) >>
                           32);
  if (round_trip > 0) {
    microseconds += round_trip / 2;
  }

  output->unix_microseconds = unix_seconds * 1000000LL + microseconds;
  output->received_monotonic_microseconds = received_monotonic;
  return QueryResult::kSuccess;
}

QueryResult query_socket(int socket_fd, const struct sockaddr_in& server,
                         NtpSample* output) {
  // A connected UDP socket only delivers datagrams from the server's address
  // and port, so the kernel filters out traffic from any other endpoint.
  if (connect(socket_fd, reinterpret_cast<const struct sockaddr*>(&server),
              sizeof(server)) != 0) {
    log_message("connect failed: errno=%d\n", errno);
    return QueryResult::kRetry;
  }
  if (!set_socket_timeout(socket_fd, SO_SNDTIMEO, kSocketTimeoutMicroseconds)) {
    return QueryResult::kRetry;
  }

  uint8_t request[kNtpPacketSize] = {};
  // Leap indicator 0, version 4, client mode 3.
  request[0] = kNtpClientFlags;
  write_request_nonce(request);

  int64_t start_microseconds = 0;
  if (!monotonic_microseconds(&start_microseconds)) {
    return QueryResult::kRetry;
  }

  ssize_t sent = send(socket_fd, request, sizeof(request), 0);
  if (sent != static_cast<ssize_t>(sizeof(request))) {
    log_message("send failed: errno=%d\n", errno);
    return QueryResult::kRetry;
  }

  // Keep reading until a response that matches this request arrives or the
  // timeout expires, so one stray datagram cannot end the attempt early.
  int64_t deadline = start_microseconds + kSocketTimeoutMicroseconds;
  for (;;) {
    int64_t now_microseconds = 0;
    if (!monotonic_microseconds(&now_microseconds)) {
      return QueryResult::kRetry;
    }
    if (now_microseconds >= deadline) {
      log_message("timed out waiting for a matching NTP response\n");
      return QueryResult::kRetry;
    }
    if (!set_socket_timeout(socket_fd, SO_RCVTIMEO,
                            deadline - now_microseconds)) {
      return QueryResult::kRetry;
    }

    uint8_t response[kMaxNtpResponseSize] = {};
    ssize_t received = recv(socket_fd, response, sizeof(response), 0);
    int receive_errno = errno;
    int64_t end_microseconds = 0;
    if (!monotonic_microseconds(&end_microseconds)) {
      return QueryResult::kRetry;
    }

    if (received < 0) {
      if (receive_errno == EINTR) {
        continue;
      }
      if (receive_errno == EAGAIN || receive_errno == EWOULDBLOCK) {
        log_message("timed out waiting for an NTP response\n");
        return QueryResult::kRetry;
      }
      log_message("recv failed: errno=%d\n", receive_errno);
      return QueryResult::kRetry;
    }
    if (received < static_cast<ssize_t>(kNtpPacketSize)) {
      log_message("ignoring short NTP response: %lld bytes\n",
                  static_cast<long long>(received));
      continue;
    }
    if (memcmp(response + kNtpOriginateTimestampOffset,
               request + kNtpTransmitTimestampOffset,
               kNtpTimestampSize) != 0) {
      log_message("ignoring NTP response that does not match the request\n");
      continue;
    }

    return parse_response(response, end_microseconds - start_microseconds,
                          end_microseconds, output);
  }
}

QueryResult request_time(const struct sockaddr_in& server, NtpSample* output) {
  if (!output) {
    return QueryResult::kRetry;
  }

  int socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (socket_fd < 0) {
    log_message("socket failed: errno=%d\n", errno);
    return QueryResult::kRetry;
  }

  QueryResult result = query_socket(socket_fd, server, output);
  close(socket_fd);
  return result;
}

bool format_utc(time_t seconds, char* output, size_t output_size) {
  if (!output || output_size == 0) {
    return false;
  }

  struct tm broken_down = {};
  if (!gmtime_r(&seconds, &broken_down)) {
    return false;
  }

  return strftime(output, output_size, "%Y-%m-%d %H:%M:%S UTC", &broken_down) >
         0;
}

bool set_system_time(const NtpSample& sample, struct timeval* applied) {
  // Account for the time spent since the response arrived (validation,
  // logging) so the clock is set to the server's time as of right now.
  int64_t now_monotonic = 0;
  if (!monotonic_microseconds(&now_monotonic)) {
    return false;
  }
  int64_t elapsed = now_monotonic - sample.received_monotonic_microseconds;
  if (elapsed < 0) {
    elapsed = 0;
  }
  int64_t target = sample.unix_microseconds + elapsed;

  struct timeval candidate = {};
  candidate.tv_sec = static_cast<time_t>(target / 1000000LL);
  candidate.tv_usec = static_cast<suseconds_t>(target % 1000000LL);
  if (settimeofday(&candidate, nullptr) != 0) {
    log_message("settimeofday failed: errno=%d\n", errno);
    return false;
  }

  struct timeval verified = {};
  if (gettimeofday(&verified, nullptr) != 0) {
    log_message("gettimeofday verification failed: errno=%d\n", errno);
    return false;
  }

  log_message("applied %lld microseconds of processing delay\n",
              static_cast<long long>(elapsed));

  int64_t difference =
      (static_cast<int64_t>(verified.tv_sec) -
       static_cast<int64_t>(candidate.tv_sec)) *
          1000000LL +
      static_cast<int64_t>(verified.tv_usec) -
      static_cast<int64_t>(candidate.tv_usec);
  if (difference < 0) {
    difference = -difference;
  }
  log_message("clock verification delta: %lld microseconds\n",
              static_cast<long long>(difference));
  if (difference > kMaxClockVerificationDeltaMicroseconds) {
    log_message("clock verification exceeded the allowed delta\n");
    return false;
  }

  *applied = candidate;
  return true;
}

// The console keeps a second clock beside the system clock: the "network"
// clock (sceRtcGetCurrentNetworkTick in libSceRtc). A console that is signed
// in to PlayStation Network gets it from there; one that never is has no
// value in it at all (the call answers 0x80b50001), however correct its
// system clock. Parts of the system read only this clock. The PlayReady DRM
// is one: without a network clock every licence that carries dates is
// treated as unusable, so video apps fail although the date and time shown
// on screen are right.
//
// There is one time to sync, so once the system clock has been set and
// verified, the same value is given to the network clock: read with
// sceRtcGetCurrentTick, handed to sceRtcSetCurrentNetworkTick, and read back.
// Only that value is ever written, never one of our own making. A network
// clock that already agrees with the system clock is left alone.
//
// libSceRtc is loaded by name at run time; the payload SDK has no link
// library for it. A tick is microseconds since 0001-01-01, in a struct of
// one 64-bit number (the PS4 SDK's SceRtcTick).
struct RtcTick {
  uint64_t tick;
};

bool network_clock_delta_ok(uint64_t system_tick, uint64_t network_tick) {
  uint64_t difference = system_tick > network_tick ? system_tick - network_tick
                                                    : network_tick - system_tick;
  return difference <=
         static_cast<uint64_t>(kMaxClockVerificationDeltaMicroseconds);
}

bool synchronize_network_clock() {
  void* library = dlopen("libSceRtc.sprx", RTLD_LAZY);
  if (library == nullptr) {
    log_message("libSceRtc.sprx could not be loaded\n");
    g_network_clock_status = "network clock: clock library not available";
    return false;
  }

  using TickFunction = int (*)(RtcTick*);
  auto get_system =
      reinterpret_cast<TickFunction>(dlsym(library, "sceRtcGetCurrentTick"));
  auto get_network = reinterpret_cast<TickFunction>(
      dlsym(library, "sceRtcGetCurrentNetworkTick"));
  auto set_network = reinterpret_cast<TickFunction>(
      dlsym(library, "sceRtcSetCurrentNetworkTick"));
  if (get_system == nullptr || get_network == nullptr ||
      set_network == nullptr) {
    log_message("libSceRtc lacks a function this needs\n");
    g_network_clock_status = "network clock: not supported on this firmware";
    return false;
  }

  RtcTick system_tick = {};
  int result = get_system(&system_tick);
  if (result != 0) {
    log_message("sceRtcGetCurrentTick failed: rc=0x%08x\n",
                static_cast<unsigned int>(result));
    g_network_clock_status = "network clock: system clock could not be read";
    return false;
  }

  RtcTick network_tick = {};
  result = get_network(&network_tick);
  log_message("network clock before: rc=0x%08x tick=%llu (system tick=%llu)\n",
              static_cast<unsigned int>(result),
              static_cast<unsigned long long>(network_tick.tick),
              static_cast<unsigned long long>(system_tick.tick));
  if (result == 0 &&
      network_clock_delta_ok(system_tick.tick, network_tick.tick)) {
    g_network_clock_status = "network clock: already in step";
    return true;
  }

  result = set_network(&system_tick);
  if (result != 0) {
    log_message("sceRtcSetCurrentNetworkTick failed: rc=0x%08x\n",
                static_cast<unsigned int>(result));
    g_network_clock_status = "network clock: the console refused the change";
    return false;
  }

  RtcTick verified = {};
  RtcTick system_now = {};
  result = get_network(&verified);
  int system_result = get_system(&system_now);
  log_message("network clock after: rc=0x%08x tick=%llu\n",
              static_cast<unsigned int>(result),
              static_cast<unsigned long long>(verified.tick));
  if (result != 0 || system_result != 0 ||
      !network_clock_delta_ok(system_now.tick, verified.tick)) {
    g_network_clock_status = "network clock: set, but it did not read back";
    return false;
  }

  g_network_clock_status = "network clock: set to the system clock";
  return true;
}

// Sets *resolved when the name gave at least one address to ask.
bool query_server(const char* server_name, NtpSample* sample, bool* resolved) {
  struct sockaddr_in addresses[kMaxAddressesPerServer] = {};
  size_t address_count =
      resolve_server(server_name, addresses, kMaxAddressesPerServer);
  if (address_count == 0) {
    return false;
  }
  *resolved = true;

  for (int attempt = 0; attempt < kAttemptsPerServer; ++attempt) {
    // Spread the attempts over every address the name resolved to, so one
    // unreachable pool member does not use up all of them.
    const struct sockaddr_in& address =
        addresses[static_cast<size_t>(attempt) % address_count];
    char address_text[INET_ADDRSTRLEN] = {};
    if (!inet_ntop(AF_INET, &address.sin_addr, address_text,
                   sizeof(address_text))) {
      snprintf(address_text, sizeof(address_text), "?");
    }
    log_message("querying %s [%s] (attempt %d/%d)\n", server_name,
                address_text, attempt + 1, kAttemptsPerServer);

    QueryResult result = request_time(address, sample);
    if (result == QueryResult::kSuccess) {
      return true;
    }
    if (result == QueryResult::kSkipServer) {
      return false;
    }
    if (attempt + 1 < kAttemptsPerServer) {
      sleep(kRetryDelaySeconds);
    }
  }
  return false;
}

bool is_config_blank(char character) {
  return character == ' ' || character == '\t' || character == '\r' ||
         character == '\n';
}

bool is_hostname_character(char character) {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '.' ||
         character == '-' || character == '_';
}

// Returns the next whitespace-separated word at *cursor, ended in place, or
// nullptr at the end of the line.
char* next_config_word(char** cursor) {
  char* start = *cursor;
  while (*start && is_config_blank(*start)) {
    ++start;
  }
  if (!*start) {
    *cursor = start;
    return nullptr;
  }

  char* end = start;
  while (*end && !is_config_blank(*end)) {
    ++end;
  }
  if (*end) {
    *end = '\0';
    ++end;
  }
  *cursor = end;
  return start;
}

// Reads the `server` and `pool` lines of `path` into `list`. Returns false
// when the file cannot be opened.
bool read_config(const char* path, ServerList* list) {
  FILE* file = fopen(path, "r");
  if (!file) {
    if (errno != ENOENT) {
      log_message("%s could not be opened: errno=%d\n", path, errno);
    }
    return false;
  }

  list->count = 0;
  char line[kMaxConfigLineLength] = {};
  size_t line_number = 0;
  bool in_long_line = false;
  for (;;) {
    if (line_number == kMaxConfigLines) {
      log_message("%s: more than %zu lines; the rest are ignored\n", path,
                  kMaxConfigLines);
      break;
    }
    // Cleared first so that a newline found below is one fgets just read,
    // even when the line holds a NUL byte and strlen would stop early.
    memset(line, 0, sizeof(line));
    if (!fgets(line, sizeof(line), file)) {
      if (ferror(file)) {
        log_message("%s: read error after line %zu\n", path, line_number);
      }
      break;
    }
    bool ends_line =
        memchr(line, '\n', sizeof(line) - 1) != nullptr || feof(file);
    if (in_long_line) {
      // The rest of a line that did not fit in the buffer.
      in_long_line = !ends_line;
      continue;
    }
    ++line_number;
    if (!ends_line) {
      log_message("%s:%zu: line too long; ignored\n", path, line_number);
      in_long_line = true;
      continue;
    }

    char* comment = strchr(line, '#');
    if (comment) {
      *comment = '\0';
    }
    char* cursor = line;
    if (line_number == 1 && memcmp(line, "\xEF\xBB\xBF", 3) == 0) {
      // A UTF-8 byte order mark, as some Windows editors write.
      cursor += 3;
    }
    // `servers` is OpenNTPD's name for a host whose every address is used.
    char* keyword = next_config_word(&cursor);
    if (!keyword || (strcmp(keyword, "server") != 0 &&
                     strcmp(keyword, "pool") != 0 &&
                     strcmp(keyword, "servers") != 0)) {
      continue;
    }

    // Options such as ntpd's -4 may come before the host.
    char* host = next_config_word(&cursor);
    while (host && host[0] == '-') {
      host = next_config_word(&cursor);
    }
    if (!host) {
      log_message("%s:%zu: %s without a host; ignored\n", path, line_number,
                  keyword);
      continue;
    }
    size_t host_length = strlen(host);
    bool valid = host_length <= kMaxHostnameLength;
    for (size_t i = 0; valid && i < host_length; ++i) {
      valid = is_hostname_character(host[i]);
    }
    if (!valid) {
      log_message("%s:%zu: \"%.64s\" is not a host name or IPv4 address; "
                  "ignored\n",
                  path, line_number, host);
      continue;
    }
    if (strncmp(host, "127.127.", 8) == 0) {
      // ntpd's reference-clock drivers (127.127.1.0 is the local clock):
      // not a server that can be asked.
      log_message("%s:%zu: %s is an ntpd reference clock; ignored\n", path,
                  line_number, host);
      continue;
    }
    if (list->count == kMaxServers) {
      log_message("%s:%zu: more than %zu servers; the rest are ignored\n",
                  path, line_number, kMaxServers);
      break;
    }

    memcpy(list->names[list->count], host, host_length + 1);
    list->entries[list->count] = list->names[list->count];
    ++list->count;
  }

  fclose(file);
  return true;
}

// Fills `list` with the servers from the first ntp.conf that names any, or
// else with the built-in servers.
void choose_servers(ServerList* list) {
  for (const char* path : kConfigPaths) {
    if (!read_config(path, list)) {
      continue;
    }
    if (list->count > 0) {
      log_message("using %zu server(s) from %s\n", list->count, path);
      return;
    }
    log_message("%s names no server; ignored\n", path);
  }

  list->count = 0;
  for (const char* server_name : kNtpServers) {
    list->entries[list->count] = server_name;
    ++list->count;
  }
  log_message("using the built-in servers\n");
}

SyncResult synchronize_system_time(char* time_text, size_t time_text_size,
                                   bool* network_clock_set) {
  log_message("PS5 time & date sync v%s %s\n", kVersion, kCredit);

  NetworkSession network;
  if (!network.initialize()) {
    return SyncResult::kNetworkError;
  }

  ServerList servers = {};
  choose_servers(&servers);

  NtpSample sample = {};
  bool received_time = false;
  bool any_resolved = false;
  for (size_t i = 0; i < servers.count; ++i) {
    if (query_server(servers.entries[i], &sample, &any_resolved)) {
      received_time = true;
      break;
    }
  }

  if (!received_time) {
    log_message("no valid NTP response was received\n");
    // Nothing was ever asked when no name gave an address.
    return any_resolved ? SyncResult::kNoResponse
                        : SyncResult::kNoServerFound;
  }

  struct timeval applied = {};
  if (!set_system_time(sample, &applied)) {
    return SyncResult::kClockError;
  }

  if (format_utc(applied.tv_sec, time_text, time_text_size)) {
    log_message("system clock set to %s\n", time_text);
  } else {
    time_text[0] = '\0';
  }

  // The system clock is right; now the console's other clock. A failure
  // here does not undo the system clock, and is said in the notification.
  *network_clock_set = synchronize_network_clock();
  log_message("%s\n", g_network_clock_status);

  log_message("date/time synchronization completed\n");
  return SyncResult::kSynchronized;
}

}  // namespace

int main() {
  // The output goes to whatever the loader handed over; if its reader has
  // gone, a write must fail rather than end the program before the clock
  // is set.
  signal(SIGPIPE, SIG_IGN);

  char time_text[64] = {};
  bool network_clock_set = false;
  SyncResult result = synchronize_system_time(time_text, sizeof(time_text),
                                              &network_clock_set);
  notify_user(result, time_text);
  // 0: both clocks set; 1: the system clock was not set; 2: the system clock
  // was set but the network clock was not.
  if (result != SyncResult::kSynchronized) {
    return 1;
  }
  return network_clock_set ? 0 : 2;
}
