// The few socket and file calls the shared headers make that differ on Windows (the Windows host builds
// them with MinGW-w64). Sockets stay `int`: Winsock's SOCKET values fit, and OpenSSL's SSL_set_fd takes
// an int on Windows too. On Linux everything here is the plain POSIX call.
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>

namespace fp {

// Once per process before any socket (Winsock); nothing on Linux.
inline bool net_init() {
#ifdef _WIN32
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
#else
    return true;
#endif
}

inline void close_socket(int s) {
#ifdef _WIN32
    closesocket(SOCKET(s));
#else
    ::close(s);
#endif
}

inline void set_nonblocking(int s) {
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(SOCKET(s), FIONBIO, &on);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
}

// Blocking reads and writes give up after ms.
inline void set_socket_timeouts(int s, int ms) {
#ifdef _WIN32
    DWORD t = DWORD(ms);
    setsockopt(SOCKET(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
    setsockopt(SOCKET(s), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
#else
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

// The last socket call failed because it would block or timed out.
inline bool socket_would_block() {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAETIMEDOUT;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

// Waits until s is readable (or writable), up to ms. >0 ready, 0 timeout, <0 error.
inline int wait_socket(int s, bool for_write, int ms) {
#ifdef _WIN32
    WSAPOLLFD p{};
    p.fd = SOCKET(s);
    p.events = for_write ? POLLWRNORM : POLLRDNORM;
    return WSAPoll(&p, 1, ms);
#else
    pollfd p{s, short(for_write ? POLLOUT : POLLIN), 0};
    return poll(&p, 1, ms);
#endif
}

// Replaces path atomically (temp file + rename). mode applies on Linux; on Windows the file inherits
// its directory's permissions (the state directory is restricted when it is created).
inline bool write_file_atomic(const std::string& path, const std::string& text, unsigned mode) {
    std::string tmp = path + ".tmp";
#ifdef _WIN32
    (void)mode;
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = std::fflush(f) == 0 && _commit(_fileno(f)) == 0 && ok;
    ok = std::fclose(f) == 0 && ok;
    return ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode_t(mode));
    if (fd < 0) return false;
    fchmod(fd, mode_t(mode));
    bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
    ok = fsync(fd) == 0 && ok;
    close(fd);
    return ok && rename(tmp.c_str(), path.c_str()) == 0;
#endif
}

// Creates path exclusively (fails if it exists) for writing, with mode on Linux.
inline FILE* create_exclusive(const std::string& path, unsigned mode) {
#ifdef _WIN32
    (void)mode;
    int fd = _open(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    return fd >= 0 ? _fdopen(fd, "wb") : nullptr;
#else
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode_t(mode));
    if (fd < 0) return nullptr;
    fchmod(fd, mode_t(mode));   // umask aside
    FILE* f = fdopen(fd, "w");
    if (!f) close(fd);
    return f;
#endif
}

}  // namespace fp
