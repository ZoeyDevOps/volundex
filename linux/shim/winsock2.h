// Volundex - POSIX winsock2 shim. SPDX-License-Identifier: Apache-2.0
// Thin layer over POSIX sockets for the Win32 socket calls in src/api.cpp and
// src/http.cpp. SOCKET is an int fd; the Windows-only option shapes
// (SO_RCVTIMEO/SO_SNDTIMEO take a DWORD of milliseconds) are translated in
// shim_setsockopt().
#pragma once
#ifndef VOLUNDEX_LINUX_WINSOCK2_H
#define VOLUNDEX_LINUX_WINSOCK2_H

#include "windows.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>

#ifndef INVALID_SOCKET
#define INVALID_SOCKET ((SOCKET)(~0))
#endif
#ifndef SOCKET_ERROR
#define SOCKET_ERROR (-1)
#endif

#define AF_INET_ 2
#define SO_EXCLUSIVEADDRUSE (-5)
#ifndef SD_RECEIVE
#define SD_RECEIVE 0
#define SD_SEND    1
#define SD_BOTH    2
#endif

#ifndef WSAEWOULDBLOCK
#define WSAEWOULDBLOCK        10035
#define WSAEINPROGRESS         10036
#define WSAEALREADY            10037
#define WSAENOTSOCK            10038
#define WSAEDESTADDRREQ        10039
#define WSAEMSGSIZE            10040
#define WSAEPROTOTYPE          10041
#define WSAENOPROTOOPT         10042
#define WSAEPROTONOSUPPORT     10043
#define WSAEOPNOTSUPP          10045
#define WSAEAFNOSUPPORT        10047
#define WSAEADDRINUSE          10048
#define WSAEADDRNOTAVAIL       10049
#define WSAENETDOWN            10050
#define WSAENETUNREACH         10051
#define WSAENETRESET           10052
#define WSAECONNABORTED        10053
#define WSAECONNRESET          10054
#define WSAENOBUFS             10055
#define WSAEISCONN             10056
#define WSAENOTCONN            10057
#define WSAESHUTDOWN           10058
#define WSAETIMEDOUT           10060
#define WSAECONNREFUSED        10061
#define WSAEHOSTDOWN           10064
#define WSAEHOSTUNREACH        10065
#define WSAEINVAL              10022
#endif

typedef struct WSAData {
    WORD           wVersion;
    WORD           wHighVersion;
    unsigned short iMaxSockets;
    unsigned short iMaxUdpDg;
    char*          lpVendorInfo;
    char           szDescription[257];
    char           szSystemStatus[129];
} WSADATA, *LPWSADATA;

#ifdef __cplusplus
extern "C" {
#endif
int WSAStartup(WORD wVersionRequested, LPWSADATA lpWSAData);
int WSACleanup(void);
int WSAGetLastError(void);
void WSASetLastError(int iError);
#ifdef __cplusplus
}
#endif

// The Windows code passes an `int*` length to getsockname/getpeername; POSIX
// declares socklen_t*. These exact-match overloads bridge the two.
inline int getsockname(SOCKET s, struct sockaddr* addr, int* len) {
    socklen_t l = len ? (socklen_t)*len : 0;
    const int r = ::getsockname(s, addr, &l);
    if (len) *len = (int)l;
    return r;
}
inline int getpeername(SOCKET s, struct sockaddr* addr, int* len) {
    socklen_t l = len ? (socklen_t)*len : 0;
    const int r = ::getpeername(s, addr, &l);
    if (len) *len = (int)l;
    return r;
}
inline int shim_closesocket(SOCKET s) { return ::close(s); }
#define closesocket shim_closesocket

// Windows setsockopt: SO_RCVTIMEO/SO_SNDTIMEO carry a DWORD of milliseconds;
// POSIX carries a struct timeval. SO_EXCLUSIVEADDRUSE has no POSIX analogue
// (SO_REUSEADDR is off by default) and is accepted as a no-op.
int shim_setsockopt(SOCKET s, int level, int optname, const void* optval, int optlen);
#define setsockopt shim_setsockopt

// POSIX select() ignores descriptors >= nfds; the Winsock call sites pass
// nfds = 0 because Windows ignores that argument. Derive the bound from the
// sets so a readable socket is actually reported.
inline int shim_select(int nfds, fd_set* r, fd_set* w, fd_set* e, struct timeval* tv) {
    int maxfd = -1;
    for (int i = 0; i < FD_SETSIZE; ++i) {
        if ((r && FD_ISSET(i, r)) || (w && FD_ISSET(i, w)) || (e && FD_ISSET(i, e))) maxfd = i;
    }
    const int n = (nfds > maxfd) ? nfds : maxfd + 1;
    return ::select(n, r, w, e, tv);
}
#define select shim_select

// Windows has no SIGPIPE: send() on a connection the client has left returns an
// error. Linux kills the process instead unless MSG_NOSIGNAL is given, so one
// browser tab closed at the wrong moment used to end the whole server.
inline int shim_send(SOCKET s, const void* buf, int len, int flags) {
    for (;;) {
        const ssize_t n = ::send(s, buf, (size_t)len, flags | MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        return (int)n;
    }
}
#define send shim_send

// Windows' SOCKET result for bind/listen/connect is the same 0/-1 as POSIX.
#ifndef WSAAPI
#define WSAAPI
#endif

#endif // VOLUNDEX_LINUX_WINSOCK2_H
