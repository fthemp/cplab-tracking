/* getnameinfo and gethostname are declared by ESP-IDF but not implemented.
 * open62541 only uses them to log addresses (numeric form is enough). */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>

int getnameinfo(const struct sockaddr* sa, socklen_t salen, char* host, socklen_t hostlen,
                char* serv, socklen_t servlen, int flags) {
  (void)salen; (void)flags;
  if (sa->sa_family == AF_INET) {
    const struct sockaddr_in* in = (const struct sockaddr_in*)sa;
    if (host && hostlen) inet_ntop(AF_INET, &in->sin_addr, host, hostlen);
    if (serv && servlen) snprintf(serv, servlen, "%u", (unsigned)ntohs(in->sin_port));
    return 0;
  }
#if LWIP_IPV6
  if (sa->sa_family == AF_INET6) {
    const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)sa;
    if (host && hostlen) inet_ntop(AF_INET6, &in6->sin6_addr, host, hostlen);
    if (serv && servlen) snprintf(serv, servlen, "%u", (unsigned)ntohs(in6->sin6_port));
    return 0;
  }
#endif
  return EAI_FAMILY;
}

int gethostname(char* name, size_t len) {
  if (!name || !len) return -1;
  strncpy(name, "tab5", len);
  name[len - 1] = 0;
  return 0;
}
