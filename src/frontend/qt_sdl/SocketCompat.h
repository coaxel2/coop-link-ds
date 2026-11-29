// The bridge network code is written against Winsock.  This header gives it the
// same names on POSIX systems, and keeps the behaviour differences in one place.

#ifndef SOCKETCOMPAT_H
#define SOCKETCOMPAT_H

#ifdef _WIN32

// must precede any windows.h (pulled in by SDL) to get winsock2, not winsock1
#include <winsock2.h>
#include <ws2tcpip.h>

#else

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef int SOCKET;
typedef unsigned int DWORD;
struct WSADATA {};

constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SOCKET_ERROR = -1;
constexpr int WSAEWOULDBLOCK = EWOULDBLOCK;

#define MAKEWORD(lo, hi) 0

// Every path into the bridge calls this first.  A send on a closed socket is an
// error return on Windows, but here it raises SIGPIPE and would end the emulator.
inline int WSAStartup(int, WSADATA*)
{
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

// A non-blocking connect() reports EINPROGRESS here, WSAEWOULDBLOCK on Windows.
inline int WSAGetLastError()
{
    return (errno == EINPROGRESS) ? WSAEWOULDBLOCK : errno;
}

inline int WSACleanup()
{
    return 0;
}

inline int closesocket(SOCKET s)
{
    return ::close(s);
}

inline int ioctlsocket(SOCKET s, unsigned long cmd, u_long* arg)
{
    int value = (int)*arg;
    return ::ioctl(s, cmd, &value);
}

inline unsigned int GetTickCount()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// Short host name, without the .local suffix macOS adds.  Longer names are cut
// to fit, where Windows would fail: callers only ever show this to other players.
inline int GetComputerNameA(char* out, DWORD* size)
{
    char host[256];
    if (gethostname(host, sizeof(host)) != 0) return 0;
    host[sizeof(host) - 1] = 0;
    if (char* dot = strchr(host, '.')) *dot = 0;
    DWORD n = (DWORD)strlen(host);
    if (n >= *size) n = *size - 1;
    memcpy(out, host, n);
    out[n] = 0;
    *size = n;
    return 1;
}

#endif // _WIN32

// State of a non-blocking connect(): 1 connected, 0 still going, -1 failed.
inline int socketConnectPoll(SOCKET s)
{
    fd_set wr, ex;
    FD_ZERO(&wr); FD_ZERO(&ex);
    FD_SET(s, &wr); FD_SET(s, &ex);
    timeval tv = {0, 0};

    // Winsock ignores the first argument; POSIX needs the highest fd + 1.
    int r = select((int)s + 1, NULL, &wr, &ex, &tv);
    if (r <= 0) return 0;
    if (FD_ISSET(s, &ex)) return -1;
    if (!FD_ISSET(s, &wr)) return 0;

    // POSIX reports a refused connection as writable, with the reason in SO_ERROR.
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0 || err != 0) return -1;
    return 1;
}

#endif // SOCKETCOMPAT_H
