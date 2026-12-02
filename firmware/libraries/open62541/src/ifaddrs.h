#pragma once
/* Stand-ins for POSIX network functions that lwIP (ESP32) does not provide.
 * open62541 includes this header after <netdb.h> and <arpa/inet.h>. */
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>

struct ifaddrs {
  struct ifaddrs* ifa_next;
  char* ifa_name;
  unsigned int ifa_flags;
  struct sockaddr* ifa_addr;
  struct sockaddr* ifa_netmask;
  void* ifa_data;
};
static inline int getifaddrs(struct ifaddrs** ifap) { *ifap = NULL; errno = ENOSYS; return -1; }
static inline void freeifaddrs(struct ifaddrs* ifa) { (void)ifa; }

#ifndef NI_NUMERICHOST
#define NI_NUMERICHOST 1
#endif
#ifndef NI_NUMERICSERV
#define NI_NUMERICSERV 2
#endif
#ifndef NI_MAXHOST
#define NI_MAXHOST 1025
#endif
static inline const char* gai_strerror(int code) { (void)code; return "address lookup failed"; }

/* getnameinfo: declared (and provided) by ESP-IDF's lwIP */
