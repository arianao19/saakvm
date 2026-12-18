#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700  /* gettimeofday is XSI; the BSDs hide it otherwise */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#ifdef _WIN32
#define FD_SETSIZE 1100  /* Winsock fd_set is a list; room for every server client */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ntsecapi.h>
#include <aclapi.h>
#include <io.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
/* Winsock takes SOCKET and char buffers; the casts keep the POSIX call sites unchanged. */
#define setsockopt(fd, level, name, value, size) \
    setsockopt((SOCKET)(fd), level, name, (const char *)(value), (int)(size))
#define send(fd, buf, size, flags) send((SOCKET)(fd), (const char *)(buf), (int)(size), flags)
#define fsync _commit
typedef long suseconds_t;  /* type of Winsock timeval.tv_usec */
#define lstat stat  /* no lstat; the regular-file and size checks still apply */
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <string.h>

#include "monocypher.h"
#include "net.h"

int random_bytes(uint8_t *buf, size_t size)
{
#ifdef _WIN32
    /* RtlGenRandom (SystemFunction036) exists from XP on, unlike BCryptGenRandom. */
    return RtlGenRandom(buf, (ULONG)size) != 0;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return 0;
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(fd, buf + used, size - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return 0;
        }
        used += (size_t)n;
    }
    close(fd);
    return 1;
#endif
}

int ephemeral_make(Ephemeral *e)
{
    if (!random_bytes(e->secret, 32))
        return 0;
    crypto_x25519_public_key(e->pub, e->secret);
    return 1;
}

#ifdef _WIN32
/* Mode bits mean nothing on Windows; the DACL plays the role of 0600. */
static TOKEN_USER *current_user(void)
{
    HANDLE token;
    DWORD size = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return NULL;
    GetTokenInformation(token, TokenUser, NULL, 0, &size);
    TOKEN_USER *user = size ? malloc(size) : NULL;
    if (user && !GetTokenInformation(token, TokenUser, user, size, &size)) {
        free(user);
        user = NULL;
    }
    CloseHandle(token);
    return user;
}

/* Replaces inherited entries with one for the current user only. */
static int make_private(const char *path)
{
    TOKEN_USER *user = current_user();
    if (!user)
        return 0;
    DWORD size = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + GetLengthSid(user->User.Sid);
    PACL acl = malloc(size);
    int ok = acl && InitializeAcl(acl, size, ACL_REVISION)
        && AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, user->User.Sid)
        && SetNamedSecurityInfoA((char *)path, SE_FILE_OBJECT,
                                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                 NULL, NULL, acl, NULL) == ERROR_SUCCESS;
    free(acl);
    free(user);
    return ok;
}

/* Like the POSIX check: only the user, SYSTEM and Administrators may be granted access. */
static int is_private(HANDLE file)
{
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd)
        != ERROR_SUCCESS)
        return 0;
    TOKEN_USER *user = current_user();
    BYTE system[SECURITY_MAX_SID_SIZE], admins[SECURITY_MAX_SID_SIZE];
    DWORD system_size = sizeof system, admins_size = sizeof admins;
    /* A NULL DACL grants everyone everything. */
    int ok = dacl && user && CreateWellKnownSid(WinLocalSystemSid, NULL, system, &system_size)
        && CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, admins, &admins_size);
    for (DWORD i = 0; ok && i < dacl->AceCount; ++i) {
        ACE_HEADER *ace;
        if (!GetAce(dacl, i, (void **)&ace))
            ok = 0;
        else if (ace->AceType == ACCESS_DENIED_ACE_TYPE)
            continue;  /* denials only narrow access */
        else if (ace->AceType != ACCESS_ALLOWED_ACE_TYPE)
            ok = 0;
        else {
            PSID sid = &((ACCESS_ALLOWED_ACE *)ace)->SidStart;
            ok = EqualSid(sid, user->User.Sid) || EqualSid(sid, system) || EqualSid(sid, admins);
        }
    }
    free(user);
    LocalFree(sd);
    return ok;
}
#endif

int key_generate(const char *path)
{
    uint8_t key[32];
    if (!random_bytes(key, 32))
        return 0;
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_BINARY
    flags |= O_BINARY;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0) {
        crypto_wipe(key, sizeof key);
        return 0;
    }
    int ok = 1;
#ifdef _WIN32
    /* Restrict the still-empty file before any key byte reaches it. */
    ok = make_private(path);
#endif
    size_t used = 0;
    while (ok && used < sizeof key) {
        ssize_t n = write(fd, key + used, sizeof key - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ok = 0;
            break;
        }
        used += (size_t)n;
    }
    if (ok && fsync(fd) != 0)
        ok = 0;
    if (close(fd) != 0)
        ok = 0;
    if (!ok)
        unlink(path);
    crypto_wipe(key, sizeof key);
    return ok;
}

int key_load(uint8_t psk[KEY_SIZE], const char *path)
{
    struct stat lst;
    if (lstat(path, &lst) != 0 || !S_ISREG(lst.st_mode))
        return 0;
#ifdef _WIN32
    /* Symbolic links and junctions are reparse points; lstat cannot see them. */
    DWORD attributes = GetFileAttributesA(path);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return 0;
#endif
    int flags = O_RDONLY;
#ifdef O_BINARY
    flags |= O_BINARY;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
    /* A FIFO swapped in after lstat would block open; fstat below rejects it. */
    flags |= O_NONBLOCK;
#endif
    int fd = open(path, flags);
    if (fd < 0)
        return 0;
    struct stat st;
#ifdef _WIN32
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != 32
        || !is_private((HANDLE)_get_osfhandle(fd))) {
#else
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()
        || (st.st_mode & 077) != 0 || st.st_size != 32) {
#endif
        close(fd);
        return 0;
    }
    uint8_t key[32];
    int ok = 1;
    size_t used = 0;
    while (used < sizeof key) {
        ssize_t n = read(fd, key + used, sizeof key - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ok = 0;
            break;
        }
        used += (size_t)n;
    }
    close(fd);
    if (ok)
        memcpy(psk, key, sizeof key);
    crypto_wipe(key, sizeof key);
    return ok;
}

static void sub(uint8_t out[32], const uint8_t k[64], char a, char b)
{
    uint8_t label[2] = {(uint8_t)a, (uint8_t)b};
    crypto_blake2b_keyed(out, 32, k, 64, label, 2);
}

int session_derive(Session *s, uint8_t tag_own[TAG_SIZE], uint8_t tag_peer[TAG_SIZE],
                   const uint8_t psk[KEY_SIZE], const Ephemeral *own, const uint8_t peer_pub[32], int server)
{
    uint8_t zero[32] = {0};
    if (crypto_verify32(own->pub, peer_pub) == 0)
        return 0;

    uint8_t dh[32];
    crypto_x25519(dh, own->secret, peer_pub);
    if (crypto_verify32(dh, zero) == 0) {
        crypto_wipe(dh, 32);
        return 0;
    }

    uint8_t msg[7 + 32 + 32 + 32];
    memcpy(msg, "saakvm1", 7);
    const uint8_t *e_c = server ? peer_pub : own->pub;
    const uint8_t *e_s = server ? own->pub : peer_pub;
    memcpy(msg + 7, e_c, 32);
    memcpy(msg + 7 + 32, e_s, 32);
    memcpy(msg + 7 + 64, dh, 32);

    uint8_t k[64];
    crypto_blake2b_keyed(k, 64, psk, 32, msg, sizeof msg);

    uint8_t k_cs[32], k_sc[32], ts[32], tc[32];
    sub(k_cs, k, 'c', 's');
    sub(k_sc, k, 's', 'c');
    sub(ts, k, 't', 's');
    sub(tc, k, 't', 'c');

    memcpy(s->send_key, server ? k_sc : k_cs, 32);
    memcpy(s->recv_key, server ? k_cs : k_sc, 32);
    memcpy(tag_own, server ? ts : tc, TAG_SIZE);
    memcpy(tag_peer, server ? tc : ts, TAG_SIZE);
    s->send_count = 0;
    s->recv_count = 0;

    crypto_wipe(k_cs, 32);
    crypto_wipe(k_sc, 32);
    crypto_wipe(ts, 32);
    crypto_wipe(tc, 32);
    crypto_wipe(k, 64);
    crypto_wipe(dh, 32);
    crypto_wipe(msg, sizeof msg);
    return 1;
}

static void make_nonce(uint8_t nonce[24], uint64_t counter)
{
    memset(nonce, 0, 24);
    for (size_t i = 0; i < 8; ++i)
        nonce[16 + i] = (uint8_t)(counter >> (8 * i));
}

int seal(Session *s, uint8_t out[RECORD_SIZE], const uint8_t frame[FRAME_SIZE])
{
    if (s->send_count == UINT64_MAX)
        return 0;
    uint8_t nonce[24];
    make_nonce(nonce, s->send_count);
    crypto_aead_lock(out, out + FRAME_SIZE, s->send_key, nonce, NULL, 0, frame, FRAME_SIZE);
    crypto_wipe(nonce, sizeof nonce);
    s->send_count++;
    return 1;
}

int open_record(Session *s, uint8_t frame[FRAME_SIZE], const uint8_t in[RECORD_SIZE])
{
    if (s->recv_count == UINT64_MAX)
        return 0;
    uint8_t nonce[24];
    make_nonce(nonce, s->recv_count);
    int ok = crypto_aead_unlock(frame, in + FRAME_SIZE, s->recv_key, nonce, NULL, 0, in, FRAME_SIZE) == 0;
    crypto_wipe(nonce, sizeof nonce);
    if (ok)
        s->recv_count++;
    return ok;
}

void net_close(int fd)
{
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
}

static void cloexec(int fd)
{
#ifdef _WIN32
    SetHandleInformation((HANDLE)(SOCKET)fd, HANDLE_FLAG_INHERIT, 0);
#else
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0)
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
#endif
}

static int tune_socket(int fd)
{
    int one = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) != 0)
        return 0;
    if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one) != 0)
        return 0;
#ifdef SO_NOSIGPIPE
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0)
        return 0;
#endif
    cloexec(fd);
    return 1;
}

int send_all(int fd, const uint8_t *buf, size_t size)
{
    size_t used = 0;
    while (used < size) {
        ssize_t n;
#ifdef MSG_NOSIGNAL
        n = send(fd, buf + used, size - used, MSG_NOSIGNAL);
#else
        n = send(fd, buf + used, size - used, 0);
#endif
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return 0;
        used += (size_t)n;
    }
    return 1;
}

/* Monotonic: deadlines must not move when NTP or the user sets the clock. */
static uint64_t now_ms(void)
{
#if defined(_WIN32)
    static DWORD last;
    static uint64_t high;  /* GetTickCount wraps every 49.7 days; XP lacks GetTickCount64 */
    DWORD t = GetTickCount();
    if (t < last)
        high += (uint64_t)1 << 32;
    last = t;
    return high | t;
#elif defined(__APPLE__)
    static mach_timebase_info_data_t base;
    if (!base.denom)
        mach_timebase_info(&base);
    return mach_absolute_time() * base.numer / base.denom / 1000000;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

/* An interrupted wait or transfer is retried; Winsock never reports through errno. */
#ifdef _WIN32
#define INTERRUPTED 0
#else
#define INTERRUPTED (errno == EINTR)
#endif

static int send_deadline(int fd, const uint8_t *buf, size_t size, uint64_t deadline)
{
    size_t used = 0;
    while (used < size) {
        uint64_t now = now_ms();
        if (now >= deadline)
            return 0;
        struct timeval tv = {(time_t)((deadline - now) / 1000), (suseconds_t)((deadline - now) % 1000 * 1000)};
        fd_set ready;
        FD_ZERO(&ready);
        FD_ADD(fd, &ready);
        int n = select(fd + 1, NULL, &ready, NULL, &tv);
        if (n < 0 && !INTERRUPTED)
            return 0;
        if (n <= 0)
            continue;
        ssize_t c;
#ifdef MSG_NOSIGNAL
        c = send(fd, buf + used, size - used, MSG_NOSIGNAL);
#else
        c = send(fd, buf + used, size - used, 0);
#endif
        if (c < 0 && INTERRUPTED)
            continue;
        if (c <= 0)
            return 0;
        used += (size_t)c;
    }
    return 1;
}

static int recv_deadline(int fd, uint8_t *buf, size_t size, uint64_t deadline)
{
    size_t used = 0;
    while (used < size) {
        uint64_t now = now_ms();
        if (now >= deadline)
            return 0;
        struct timeval tv = {(time_t)((deadline - now) / 1000), (suseconds_t)((deadline - now) % 1000 * 1000)};
        fd_set ready;
        FD_ZERO(&ready);
        FD_ADD(fd, &ready);
        int n = select(fd + 1, &ready, NULL, NULL, &tv);
        if (n < 0 && !INTERRUPTED)
            return 0;
        if (n <= 0)
            continue;
#ifdef _WIN32
        ssize_t c = recv((SOCKET)fd, (char *)buf + used, (int)(size - used), 0);
#else
        ssize_t c = read(fd, buf + used, size - used);
#endif
        if (c < 0 && errno == EINTR)
            continue;
        if (c <= 0)
            return 0;
        used += (size_t)c;
    }
    return 1;
}

int handshake(int fd, const uint8_t psk[KEY_SIZE], Session *s, int server)
{
    memset(s, 0, sizeof *s);
    Ephemeral own;
    if (!ephemeral_make(&own))
        return 0;

    uint64_t deadline = now_ms() + 2000;
    uint8_t peer_pub[32];
    uint8_t tag_own[TAG_SIZE], tag_peer[TAG_SIZE];
    uint8_t recv_tag[TAG_SIZE];
    int ok = 0;

    if (!server) {
        uint8_t in[48];
        if (!send_deadline(fd, own.pub, 32, deadline))
            goto out;
        if (!recv_deadline(fd, in, 48, deadline))
            goto out;
        memcpy(peer_pub, in, 32);
        if (!session_derive(s, tag_own, tag_peer, psk, &own, peer_pub, 0))
            goto out;
        if (crypto_verify16(in + 32, tag_peer) != 0)
            goto out;
        if (!send_deadline(fd, tag_own, TAG_SIZE, deadline))
            goto out;
    } else {
        uint8_t out[48];
        if (!recv_deadline(fd, peer_pub, 32, deadline))
            goto out;
        if (!session_derive(s, tag_own, tag_peer, psk, &own, peer_pub, 1))
            goto out;
        memcpy(out, own.pub, 32);
        memcpy(out + 32, tag_own, TAG_SIZE);
        if (!send_deadline(fd, out, 48, deadline))
            goto out;
        if (!recv_deadline(fd, recv_tag, TAG_SIZE, deadline))
            goto out;
        if (crypto_verify16(recv_tag, tag_peer) != 0)
            goto out;
    }
    ok = 1;

out:
    crypto_wipe(&own, sizeof own);
    crypto_wipe(peer_pub, sizeof peer_pub);
    crypto_wipe(tag_own, sizeof tag_own);
    crypto_wipe(tag_peer, sizeof tag_peer);
    crypto_wipe(recv_tag, sizeof recv_tag);
    if (!ok) {
        crypto_wipe(s, sizeof *s);
        return 0;
    }
    return 1;
}

int net_listen(const char *port)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo *addrs = NULL;
    if (getaddrinfo(NULL, port, &hints, &addrs) != 0)
        return -1;

    /* Pass 0 wants an IPv6 socket that also takes IPv4; pass 1 settles for IPv4 (OpenBSD and XP
     * cannot mix, and glibc lists 0.0.0.0 first). */
    int fd = -1, busy = 0;
    for (int pass = 0; pass < 2 && fd < 0 && !busy; ++pass)
    for (struct addrinfo *a = addrs; a; a = a->ai_next) {
        if ((a->ai_family == AF_INET6) != (pass == 0))
            continue;
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0)
            continue;
#ifndef _WIN32
        /* On Windows SO_REUSEADDR lets another process steal the port; its default suffices. */
        int one = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0) {
            close(fd);
            fd = -1;
            continue;
        }
#else
        /* Without it another program could bind the same port and take our clients. */
        BOOL exclusive = TRUE;
        setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&exclusive, sizeof exclusive);
#endif
#ifdef IPV6_V6ONLY
        if (a->ai_family == AF_INET6) {
            int zero = 0;
            if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero) != 0) {
                net_close(fd);
                fd = -1;
                continue;
            }
        }
#endif
        if (bind(fd, a->ai_addr, a->ai_addrlen) != 0) {
            /* A port in use stays in use: falling back to IPv4 would sit beside the owner. */
#ifdef _WIN32
            busy = WSAGetLastError() == WSAEADDRINUSE || WSAGetLastError() == WSAEACCES;
#else
            busy = errno == EADDRINUSE;
#endif
            net_close(fd);
            fd = -1;
            if (busy)
                break;
            continue;
        }
        if (listen(fd, SOMAXCONN) != 0) {  /* a restarted server meets every client at once */
            net_close(fd);
            fd = -1;
            continue;
        }
        break;
    }
    freeaddrinfo(addrs);
    if (fd < 0)
        return -1;
    cloexec(fd);
    return fd;
}

int handshake_answer(Session *s, uint8_t tag_peer[TAG_SIZE], uint8_t reply[48],
                     const uint8_t psk[KEY_SIZE], const uint8_t peer_pub[32])
{
    Ephemeral own;
    memset(s, 0, sizeof *s);
    if (!ephemeral_make(&own))
        return 0;
    int ok = session_derive(s, reply + 32, tag_peer, psk, &own, peer_pub, 1);
    memcpy(reply, own.pub, 32);
    crypto_wipe(&own, sizeof own);
    return ok;
}

int net_nonblocking(int fd)
{
#ifdef _WIN32
    u_long one = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &one) == 0;
#else
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

int net_accept_socket(int listener)
{
    int fd = accept(listener, NULL, NULL);
    if (fd < 0)
        return -1;
    if (!tune_socket(fd) || !net_nonblocking(fd)) {
        net_close(fd);
        return -1;
    }
    return fd;
}

static int would_block(void)
{
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

long net_recv(int fd, uint8_t *buf, size_t size)
{
#ifdef _WIN32
    long n = recv((SOCKET)fd, (char *)buf, (int)size, 0);
#else
    long n = (long)read(fd, buf, size);
#endif
    if (n > 0)
        return n;
    return n < 0 && would_block() ? 0 : -1;
}

long net_send_some(int fd, const uint8_t *buf, size_t size)
{
#ifdef MSG_NOSIGNAL
    long n = (long)send(fd, buf, size, MSG_NOSIGNAL);
#else
    long n = (long)send(fd, buf, size, 0);
#endif
    if (n >= 0)
        return n;
    return would_block() ? 0 : -1;
}

int net_send_now(int fd, const uint8_t *buf, size_t size)
{
#ifdef MSG_NOSIGNAL
    long n = (long)send(fd, buf, size, MSG_NOSIGNAL);
#else
    long n = (long)send(fd, buf, size, 0);
#endif
    return n == (long)size;
}

int net_poll(const int *fds, int count, uint8_t *readable)
{
#ifdef _WIN32
    fd_set set;
    FD_ZERO(&set);
    for (int i = 0; i < count && i < FD_SETSIZE; ++i)
        FD_SET((SOCKET)fds[i], &set);
    struct timeval none = {0, 0};
    if (count && select(0, &set, NULL, NULL, &none) < 0)
        return 0;
    for (int i = 0; i < count; ++i)
        readable[i] = i < FD_SETSIZE && FD_ISSET((SOCKET)fds[i], &set);
#else
    struct pollfd set[1100];
    if (count > 1100)
        return 0;
    for (int i = 0; i < count; ++i)
        set[i] = (struct pollfd){fds[i], POLLIN, 0};
    while (poll(set, (nfds_t)count, 0) < 0)
        if (errno != EINTR)
            return 0;
    for (int i = 0; i < count; ++i)
        readable[i] = (set[i].revents & (POLLIN | POLLERR | POLLHUP)) != 0;
#endif
    return 1;
}

int net_accept(int listener, const uint8_t psk[KEY_SIZE], Session *s)
{
    int fd = accept(listener, NULL, NULL);
    if (fd < 0)
        return -1;
    if (!tune_socket(fd) || !handshake(fd, psk, s, 1)) {
        net_close(fd);
        return -1;
    }
    return fd;
}

/* A blocking connect to a dead host waits ~75-130 s; reconnecting clients need an answer sooner. */
enum { CONNECT_MS = 3000 };

static int set_blocking(int fd, int on)
{
#ifdef _WIN32
    u_long off = !on;
    return ioctlsocket((SOCKET)fd, FIONBIO, &off) == 0;
#else
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, on ? flags & ~O_NONBLOCK : flags | O_NONBLOCK) == 0;
#endif
}

#ifdef _WIN32
/* Windows answers a RST to its SYN by sending the SYN again (twice by default), so a closed
 * port takes 2 s to refuse. SIO_TCP_INITIAL_RTO (Windows 8 and later; mstcpip.h hides it
 * below that API level) turns SYN retries off: a refusal is seen at once, and a lost SYN is
 * given up after the 1 s initial timeout, after which the client's reconnect loop tries again.
 * Older Windows rejects the ioctl and keeps the 2 s. */
static void no_syn_retries(int fd)
{
    struct {
        USHORT rtt;             /* (USHORT)-1: TCP_INITIAL_RTO_UNSPECIFIED_RTT */
        UCHAR max_syn_retries;  /* (UCHAR)-2: TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS */
    } rto = {(USHORT)-1, (UCHAR)-2};
    DWORD size = 0;
    WSAIoctl((SOCKET)fd, _WSAIOW(IOC_VENDOR, 17), &rto, sizeof rto, NULL, 0, &size, NULL, NULL);
}
#endif

static int connect_within(int fd, const struct sockaddr *to, socklen_t size, uint64_t ms)
{
    if (!set_blocking(fd, 0))
        return 0;
#ifdef _WIN32
    no_syn_retries(fd);
    int started = connect((SOCKET)fd, to, (int)size) == 0 || WSAGetLastError() == WSAEWOULDBLOCK;
#else
    int started = connect(fd, to, size) == 0 || errno == EINPROGRESS;
#endif
    if (!started)
        return 0;
    uint64_t deadline = now_ms() + ms;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= deadline)
            return 0;
        struct timeval tv = {(time_t)((deadline - now) / 1000), (suseconds_t)((deadline - now) % 1000 * 1000)};
        fd_set out, bad;
        FD_ZERO(&out);
        FD_ZERO(&bad);
        FD_ADD(fd, &out);
        FD_ADD(fd, &bad);  /* Winsock reports a refused connect here, not as writable */
        int n = select(fd + 1, NULL, &out, &bad, &tv);
        if (n < 0)
            return 0;  /* only a stop signal interrupts us; give up so it is seen */
        if (n > 0)
            break;
    }
    int error = 0;
    socklen_t length = sizeof error;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (void *)&error, &length) != 0 || error)
        return 0;
    return set_blocking(fd, 1);
}

int net_connect(const char *host, const char *port, const uint8_t psk[KEY_SIZE], Session *s)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *addrs = NULL;
    if (getaddrinfo(host, port, &hints, &addrs) != 0)
        return -1;

    int fd = -1;
    for (struct addrinfo *a = addrs; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0)
            continue;
        if (!connect_within(fd, a->ai_addr, a->ai_addrlen, CONNECT_MS)) {
            net_close(fd);
            fd = -1;
            continue;
        }
        break;
    }
    freeaddrinfo(addrs);
    if (fd < 0)
        return -1;
    if (!tune_socket(fd) || !handshake(fd, psk, s, 0)) {
        net_close(fd);
        return -1;
    }
    return fd;
}
