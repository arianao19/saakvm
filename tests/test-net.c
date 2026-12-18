#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700  /* gettimeofday is XSI; the BSDs hide it otherwise */
/* Tests rely on assert() side effects. */
#undef NDEBUG
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include "monocypher.h"
#include "net.h"

#ifndef _WIN32
/* usleep left POSIX in 2008; the BSDs and glibc hide it under 200809L. */
static void sleep_us(long us)
{
    struct timespec t = {us / 1000000, us % 1000000 * 1000};
    while (nanosleep(&t, &t) < 0 && errno == EINTR)
        ;
}

static int read_all(int fd, uint8_t *buf, size_t size)
{
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(fd, buf + used, size - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return 0;
        used += (size_t)n;
    }
    return 1;
}
#endif

static void derive_pair(Session *cli, Session *srv,
                        uint8_t cli_own[TAG_SIZE], uint8_t cli_peer[TAG_SIZE],
                        uint8_t srv_own[TAG_SIZE], uint8_t srv_peer[TAG_SIZE],
                        const uint8_t psk[KEY_SIZE])
{
    Ephemeral ec, es;
    assert(ephemeral_make(&ec));
    assert(ephemeral_make(&es));
    assert(session_derive(cli, cli_own, cli_peer, psk, &ec, es.pub, 0));
    assert(session_derive(srv, srv_own, srv_peer, psk, &es, ec.pub, 1));
}

static void core_derive(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Session cli = {0}, srv = {0};
    uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
    derive_pair(&cli, &srv, co, cp, so, sp, psk);

    assert(memcmp(cli.send_key, srv.recv_key, KEY_SIZE) == 0);
    assert(memcmp(cli.recv_key, srv.send_key, KEY_SIZE) == 0);
    assert(crypto_verify16(co, sp) == 0);
    assert(crypto_verify16(cp, so) == 0);
    assert(cli.send_count == 0 && cli.recv_count == 0);
    assert(srv.send_count == 0 && srv.recv_count == 0);

    crypto_wipe(psk, KEY_SIZE);
    crypto_wipe(&cli, sizeof cli);
    crypto_wipe(&srv, sizeof srv);
}

static void core_wrong_psk(void)
{
    uint8_t psk_a[KEY_SIZE], psk_b[KEY_SIZE];
    assert(random_bytes(psk_a, KEY_SIZE));
    assert(random_bytes(psk_b, KEY_SIZE));
    Ephemeral ec, es;
    assert(ephemeral_make(&ec));
    assert(ephemeral_make(&es));
    Session cli, srv;
    uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
    assert(session_derive(&cli, co, cp, psk_a, &ec, es.pub, 0));
    assert(session_derive(&srv, so, sp, psk_b, &es, ec.pub, 1));
    assert(crypto_verify16(co, sp) != 0);
    assert(crypto_verify16(cp, so) != 0);

    crypto_wipe(psk_a, KEY_SIZE);
    crypto_wipe(psk_b, KEY_SIZE);
    crypto_wipe(&ec, sizeof ec);
    crypto_wipe(&es, sizeof es);
    crypto_wipe(&cli, sizeof cli);
    crypto_wipe(&srv, sizeof srv);
}

static void core_reflection(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Ephemeral e;
    assert(ephemeral_make(&e));
    Session s;
    uint8_t to[TAG_SIZE], tp[TAG_SIZE];
    assert(!session_derive(&s, to, tp, psk, &e, e.pub, 0));
    assert(!session_derive(&s, to, tp, psk, &e, e.pub, 1));

    crypto_wipe(psk, KEY_SIZE);
    crypto_wipe(&e, sizeof e);
}

static void core_role_swap(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Ephemeral e1, e2;
    assert(ephemeral_make(&e1));
    assert(ephemeral_make(&e2));
    Session s1, s2;
    uint8_t o1[TAG_SIZE], p1[TAG_SIZE], o2[TAG_SIZE], p2[TAG_SIZE];
    assert(session_derive(&s1, o1, p1, psk, &e1, e2.pub, 1));
    assert(session_derive(&s2, o2, p2, psk, &e2, e1.pub, 1));
    assert(crypto_verify16(o1, p2) != 0);
    assert(crypto_verify16(o2, p1) != 0);

    crypto_wipe(psk, KEY_SIZE);
    crypto_wipe(&e1, sizeof e1);
    crypto_wipe(&e2, sizeof e2);
    crypto_wipe(&s1, sizeof s1);
    crypto_wipe(&s2, sizeof s2);
}

static void core_zero_peer(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Ephemeral e;
    assert(ephemeral_make(&e));
    uint8_t zero[32] = {0};
    Session s;
    uint8_t to[TAG_SIZE], tp[TAG_SIZE];
    assert(!session_derive(&s, to, tp, psk, &e, zero, 0));

    crypto_wipe(psk, KEY_SIZE);
    crypto_wipe(&e, sizeof e);
}

static void core_records(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    uint8_t frame[FRAME_SIZE];
    encode(frame, (Event){KEY_DOWN, 42, 0, 0});
    uint8_t record[RECORD_SIZE], out[FRAME_SIZE];
    Event e;

    {
        Session cli, srv;
        uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
        derive_pair(&cli, &srv, co, cp, so, sp, psk);
        assert(seal(&cli, record, frame));
        assert(open_record(&srv, out, record));
        assert(decode(&e, out) && e.kind == KEY_DOWN && e.code == 42);
    }

    {
        Session cli, srv;
        uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
        derive_pair(&cli, &srv, co, cp, so, sp, psk);
        assert(seal(&cli, record, frame));
        uint8_t bad[RECORD_SIZE];
        memcpy(bad, record, RECORD_SIZE);
        bad[3] ^= 0x80;
        assert(!open_record(&srv, out, bad));
        memcpy(bad, record, RECORD_SIZE);
        bad[FRAME_SIZE] ^= 0x80;
        assert(!open_record(&srv, out, bad));
    }

    {
        Session cli, srv;
        uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
        derive_pair(&cli, &srv, co, cp, so, sp, psk);
        assert(seal(&cli, record, frame));
        assert(open_record(&srv, out, record));
        assert(!open_record(&srv, out, record));
    }

    {
        Session cli, srv;
        uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
        derive_pair(&cli, &srv, co, cp, so, sp, psk);
        uint8_t r0[RECORD_SIZE], r1[RECORD_SIZE];
        assert(seal(&cli, r0, frame));
        assert(seal(&cli, r1, frame));
        assert(!open_record(&srv, out, r1));
        assert(open_record(&srv, out, r0));
        assert(open_record(&srv, out, r1));
    }

    {
        Session cli, srv;
        uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
        derive_pair(&cli, &srv, co, cp, so, sp, psk);
        cli.send_count = UINT64_MAX;
        assert(!seal(&cli, record, frame));
    }

    crypto_wipe(psk, KEY_SIZE);
}

/* Keys, tags and records exactly as docs/protocol.md defines them, rebuilt from the primitives:
 * both peers deriving the same wrong thing would still talk to each other, but not to a release. */
static void core_spec(void)
{
    uint8_t psk[KEY_SIZE];
    Ephemeral ec, es;
    for (int i = 0; i < 32; ++i) {
        psk[i] = (uint8_t)i;
        ec.secret[i] = (uint8_t)(0x40 + i);
        es.secret[i] = (uint8_t)(0x80 + i);
    }
    crypto_x25519_public_key(ec.pub, ec.secret);
    crypto_x25519_public_key(es.pub, es.secret);
    uint8_t dh[32], msg[7 + 32 + 32 + 32], k[64], want[4][32];
    crypto_x25519(dh, ec.secret, es.pub);
    memcpy(msg, "saakvm1", 7);
    memcpy(msg + 7, ec.pub, 32);
    memcpy(msg + 39, es.pub, 32);
    memcpy(msg + 71, dh, 32);
    crypto_blake2b_keyed(k, 64, psk, KEY_SIZE, msg, sizeof msg);
    const char *labels[4] = {"cs", "sc", "ts", "tc"};
    for (int i = 0; i < 4; ++i)
        crypto_blake2b_keyed(want[i], 32, k, 64, (const uint8_t *)labels[i], 2);

    Session cli, srv;
    uint8_t co[TAG_SIZE], cp[TAG_SIZE], so[TAG_SIZE], sp[TAG_SIZE];
    assert(session_derive(&cli, co, cp, psk, &ec, es.pub, 0));
    assert(session_derive(&srv, so, sp, psk, &es, ec.pub, 1));
    assert(!memcmp(cli.send_key, want[0], 32) && !memcmp(srv.recv_key, want[0], 32));
    assert(!memcmp(cli.recv_key, want[1], 32) && !memcmp(srv.send_key, want[1], 32));
    assert(!memcmp(so, want[2], TAG_SIZE) && !memcmp(cp, want[2], TAG_SIZE));
    assert(!memcmp(co, want[3], TAG_SIZE) && !memcmp(sp, want[3], TAG_SIZE));

    /* Record n: XChaCha20-Poly1305 under the direction's key, nonce 16 zero bytes || n (LE). */
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE], expect[RECORD_SIZE], out[FRAME_SIZE];
    uint8_t nonce[24] = {0};
    for (int i = 0; i < 8; ++i)
        nonce[16 + i] = (uint8_t)(8 - i);  /* 0x0102030405060708 */
    encode(frame, (Event){KEY_DOWN, 4, 0, 0});
    crypto_aead_lock(expect, expect + FRAME_SIZE, want[0], nonce, NULL, 0, frame, FRAME_SIZE);
    cli.send_count = srv.recv_count = UINT64_C(0x0102030405060708);
    assert(seal(&cli, record, frame) && !memcmp(record, expect, RECORD_SIZE));
    assert(open_record(&srv, out, record) && !memcmp(out, frame, FRAME_SIZE));
    assert(cli.send_count == UINT64_C(0x0102030405060709) && srv.recv_count == cli.send_count);
    srv.recv_count = UINT64_MAX;  /* an exhausted counter opens nothing */
    assert(!open_record(&srv, out, record));

    crypto_wipe(psk, KEY_SIZE);
    crypto_wipe(&ec, sizeof ec);
    crypto_wipe(&es, sizeof es);
    crypto_wipe(&cli, sizeof cli);
    crypto_wipe(&srv, sizeof srv);
}

#ifdef _WIN32
/* No fork() or socketpair(): the peer runs on a thread over loopback TCP, which
 * also covers net_listen, net_accept and net_connect. */
typedef struct {
    int listener, ok;
    const uint8_t *psk;
} Peer;

static int listen_any(char port[8])
{
    /* The listener may be IPv6 (dual stack); both families keep the port at the same offset. */
    struct sockaddr_storage address;
    int size = sizeof address;
    int listener = net_listen("0");
    assert(listener >= 0);
    assert(getsockname((SOCKET)listener, (struct sockaddr *)&address, &size) == 0);
    snprintf(port, 8, "%u", (unsigned)ntohs(((struct sockaddr_in *)&address)->sin_port));
    return listener;
}

static int recv_all(int fd, uint8_t *buf, int size)
{
    for (int used = 0, n; used < size; used += n)
        if ((n = recv((SOCKET)fd, (char *)buf + used, size - used, 0)) <= 0)
            return 0;
    return 1;
}

static DWORD WINAPI serve_frame(LPVOID data)
{
    Peer *peer = data;
    Session s;
    int fd = net_accept(peer->listener, peer->psk, &s);
    uint8_t in[RECORD_SIZE], frame[FRAME_SIZE];
    Event e;
    peer->ok = fd >= 0 && recv_all(fd, in, RECORD_SIZE)
        && open_record(&s, frame, in) && decode(&e, frame) && e.kind == KEY_DOWN && e.code == 7;
    if (fd >= 0)
        net_close(fd);
    return 0;
}

static void socket_roundtrip(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    char port[8];
    Peer peer = {listen_any(port), 0, psk};
    HANDLE thread = CreateThread(NULL, 0, serve_frame, &peer, 0, NULL);
    assert(thread);
    Session s;
    int fd = net_connect("127.0.0.1", port, psk, &s);
    assert(fd >= 0);
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
    encode(frame, (Event){KEY_DOWN, 7, 0, 0});
    assert(seal(&s, record, frame));
    assert(send_all(fd, record, RECORD_SIZE));
    assert(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
    assert(peer.ok);
    CloseHandle(thread);
    net_close(fd);
    net_close(peer.listener);
    crypto_wipe(psk, KEY_SIZE);
}

static DWORD WINAPI serve_none(LPVOID data)
{
    Peer *peer = data;
    Session s;
    peer->ok = net_accept(peer->listener, peer->psk, &s) < 0;
    return 0;
}

static void socket_wrong_psk(void)
{
    uint8_t psk_a[KEY_SIZE], psk_b[KEY_SIZE];
    assert(random_bytes(psk_a, KEY_SIZE));
    assert(random_bytes(psk_b, KEY_SIZE));
    char port[8];
    Peer peer = {listen_any(port), 0, psk_a};
    HANDLE thread = CreateThread(NULL, 0, serve_none, &peer, 0, NULL);
    assert(thread);
    Session s;
    assert(net_connect("127.0.0.1", port, psk_b, &s) < 0);
    assert(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
    assert(peer.ok);
    CloseHandle(thread);
    net_close(peer.listener);
    crypto_wipe(psk_a, KEY_SIZE);
    crypto_wipe(psk_b, KEY_SIZE);
}

static void socket_stall(void)
{
    char port[8];
    int listener = listen_any(port);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)atoi(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    char partial[31] = {0};
    assert(send(client, partial, sizeof partial, 0) == sizeof partial);
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Session s;
    DWORD before = GetTickCount();
    assert(net_accept(listener, psk, &s) < 0);
    DWORD elapsed = GetTickCount() - before;
    assert(elapsed >= 1800 && elapsed < 5000);  /* gives up at the 2 s deadline, not later */
    crypto_wipe(psk, KEY_SIZE);
    closesocket(client);
    net_close(listener);
}

/* socketpair() stand-in: a connected loopback TCP pair. */
static void tcp_pair(int sv[2])
{
    char port[8];
    int listener = listen_any(port);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)atoi(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(client != INVALID_SOCKET && connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    SOCKET server = accept((SOCKET)listener, NULL, NULL);
    assert(server != INVALID_SOCKET);
    net_close(listener);
    sv[0] = (int)client;
    sv[1] = (int)server;
}

/* A peer that dies mid-handshake fails it at once, not at the 2-second deadline. */
static void socket_peer_dies(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    for (int server = 0; server <= 1; ++server) {
        int sv[2];
        tcp_pair(sv);
        char partial[20] = {0};
        assert(send((SOCKET)sv[1], partial, sizeof partial, 0) == sizeof partial);
        net_close(sv[1]);
        Session s;
        DWORD before = GetTickCount();
        assert(!handshake(sv[0], psk, &s, server));
        assert(GetTickCount() - before < 1000);
        net_close(sv[0]);
    }
    crypto_wipe(psk, KEY_SIZE);
}

/* A reader that stops draining: sends fail instead of blocking, then data and EOF still arrive. */
static void socket_backpressure(void)
{
    int sv[2];
    tcp_pair(sv);
    assert(net_nonblocking(sv[0]) && net_nonblocking(sv[1]));
    uint8_t record[RECORD_SIZE] = {0}, in[RECORD_SIZE];
    assert(net_recv(sv[1], in, sizeof in) == 0);
    long sent = 0;
    while (net_send_now(sv[0], record, sizeof record))
        assert(++sent < 1000000);
    assert(sent > 0);
    assert(net_send_some(sv[0], record, sizeof record) == 0);
    assert(net_recv(sv[1], in, sizeof in) == RECORD_SIZE);
    net_close(sv[0]);
    /* Unlike a local socket, TCP may still be carrying the rest: an empty read means wait. */
    long n;
    for (int idle = 0; (n = net_recv(sv[1], in, sizeof in)) >= 0 && idle < 5000; idle += !n)
        if (!n)
            Sleep(1);
    assert(n == -1);
    net_close(sv[1]);
}

/* Writes buf in three pieces 150 ms apart, as a slow link may deliver it: well inside the
 * 2-second handshake deadline, but only if the deadline clock runs at the right rate. */
static void write_pieces(int fd, const uint8_t *buf, size_t size)
{
    size_t cut[] = {0, size / 3, size / 2, size};
    for (int i = 0; i < 3; ++i) {
        int piece = (int)(cut[i + 1] - cut[i]);
        assert(send((SOCKET)fd, (const char *)buf + cut[i], piece, 0) == piece);
        Sleep(150);
    }
}

typedef struct {
    int fd, server;
    const uint8_t *psk;
} Pieces;

static DWORD WINAPI pieces_peer(LPVOID data)
{
    const Pieces *p = data;
    Ephemeral e;
    Session s;
    uint8_t in[48], own[TAG_SIZE], peer[TAG_SIZE], out[48];
    assert(ephemeral_make(&e));
    if (p->server) {  /* the peer is a client */
        write_pieces(p->fd, e.pub, 32);
        assert(recv_all(p->fd, in, 48));
        assert(session_derive(&s, own, peer, p->psk, &e, in, 0));
        assert(crypto_verify16(in + 32, peer) == 0);
        write_pieces(p->fd, own, TAG_SIZE);
    } else {
        assert(recv_all(p->fd, in, 32));
        assert(session_derive(&s, own, peer, p->psk, &e, in, 1));
        memcpy(out, e.pub, 32);
        memcpy(out + 32, own, TAG_SIZE);
        write_pieces(p->fd, out, 48);
        assert(recv_all(p->fd, in, TAG_SIZE) && crypto_verify16(in, peer) == 0);
    }
    return 0;
}

/* The handshake waits for the rest of a message that arrives in pieces, in both roles. */
static void socket_pieces(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    for (int server = 0; server <= 1; ++server) {
        int sv[2];
        tcp_pair(sv);
        Pieces peer = {sv[1], server, psk};
        HANDLE thread = CreateThread(NULL, 0, pieces_peer, &peer, 0, NULL);
        assert(thread);
        Session s;
        assert(handshake(sv[0], psk, &s, server));
        assert(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
        CloseHandle(thread);
        net_close(sv[0]);
        net_close(sv[1]);
    }
    crypto_wipe(psk, KEY_SIZE);
}

/* FD_CLOEXEC stand-in: a started program must not inherit the socket. */
static int cloexec_set(int fd)
{
    DWORD flags;
    return GetHandleInformation((HANDLE)(SOCKET)fd, &flags) && !(flags & HANDLE_FLAG_INHERIT);
}

/* Winsock cannot report a socket's blocking mode; a read with nothing pending shows it. */
static int read_blocks(int fd)
{
    DWORD timeout = 100;
    char byte;
    assert(setsockopt((SOCKET)fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof timeout) == 0);
    int n = recv((SOCKET)fd, &byte, 1, MSG_PEEK);
    int error = WSAGetLastError();
    timeout = 0;
    assert(setsockopt((SOCKET)fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof timeout) == 0);
    assert(n == SOCKET_ERROR && (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK));
    return error == WSAETIMEDOUT;
}

/* Can this host listen on IPv6 and take IPv4 on the same socket? Not with IPv6 turned off. */
static int dual_stack(void)
{
    struct sockaddr_in6 any;  /* all zero: in6addr_any */
    memset(&any, 0, sizeof any);
    any.sin6_family = AF_INET6;
    SOCKET fd = socket(AF_INET6, SOCK_STREAM, 0);
    DWORD zero = 0;
    int ok = fd != INVALID_SOCKET
        && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&zero, sizeof zero) == 0
        && bind(fd, (struct sockaddr *)&any, sizeof any) == 0;
    if (fd != INVALID_SOCKET)
        closesocket(fd);
    return ok;
}

/* Reads one whole message the way the server does: poll, then nonblocking reads. */
static void poll_read(int fd, uint8_t *buf, size_t size)
{
    size_t used = 0;
    for (int i = 0; used < size; ++i) {
        int fds[1] = {fd};
        uint8_t ready[1];
        assert(i < 500 && net_poll(fds, 1, ready));
        long n = ready[0] ? net_recv(fd, buf + used, size - used) : 0;
        assert(n >= 0);
        used += (size_t)n;
        if (!n)
            Sleep(10);
    }
}

typedef struct {
    const char *port;
    const uint8_t *psk;
    int right;
} Dial;

static DWORD WINAPI dial_tcp(LPVOID data)
{
    const Dial *d = data;
    Session s;
    int fd = net_connect("127.0.0.1", d->port, d->psk, &s);
    assert(fd >= 0 && cloexec_set(fd));
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
    encode(frame, (Event){KEY_DOWN, 9, 0, 0});
    assert(seal(&s, record, frame) && send_all(fd, record, RECORD_SIZE));
    assert(recv_all(fd, record, RECORD_SIZE) && open_record(&s, frame, record));
    Event e;
    assert(decode(&e, frame) && e.kind == PING);
    assert(read_blocks(fd));  /* the server sends nothing more until we are gone */
    net_close(fd);
    return 0;
}

static DWORD WINAPI dial_named(LPVOID data)
{
    const Dial *d = data;
    uint8_t key[KEY_SIZE];
    memcpy(key, d->psk, KEY_SIZE);
    key[0] ^= (uint8_t)!d->right;
    Session c;
    int c_fd = net_connect("localhost", d->port, key, &c);
    assert(d->right ? c_fd >= 0 : c_fd < 0);
    if (c_fd >= 0)
        net_close(c_fd);
    return 0;
}

/* The TCP path as the server and client run it: listen on every address, connect, the
 * nonblocking server-side handshake (accept, poll, answer), then a record each way. */
static void socket_tcp(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    int listener = net_listen("0");
    assert(listener >= 0 && cloexec_set(listener) && net_nonblocking(listener));
    struct sockaddr_storage address;
    int size = sizeof address;
    assert(getsockname((SOCKET)listener, (struct sockaddr *)&address, &size) == 0);
    /* Here SO_REUSEADDR would let another program take the port: the listener holds it alone. */
    BOOL exclusive = FALSE;
    int exclusive_size = sizeof exclusive;
    assert(getsockopt((SOCKET)listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&exclusive, &exclusive_size) == 0
           && exclusive);
    /* Every address, so other computers reach it; both families where the host can. */
    if (address.ss_family == AF_INET6) {
        struct in6_addr any;
        memset(&any, 0, sizeof any);
        assert(!memcmp(&((struct sockaddr_in6 *)&address)->sin6_addr, &any, sizeof any));
    } else {
        assert(!dual_stack());
        assert(((struct sockaddr_in *)&address)->sin_addr.s_addr == htonl(INADDR_ANY));
    }
    char port[8];  /* both families keep the port at the same offset */
    snprintf(port, sizeof port, "%u", (unsigned)ntohs(((struct sockaddr_in *)&address)->sin_port));
    assert(net_listen(port) < 0);  /* in use stays in use */

    int lfds[1] = {listener};
    uint8_t ready[1] = {1};
    assert(net_poll(lfds, 1, ready) && !ready[0]);
    Dial dial = {port, psk, 1};
    HANDLE thread = CreateThread(NULL, 0, dial_tcp, &dial, 0, NULL);
    assert(thread);
    for (int i = 0; i < 500 && !ready[0]; ++i) {
        Sleep(10);
        assert(net_poll(lfds, 1, ready));
    }
    assert(ready[0]);
    int fd = net_accept_socket(listener);
    assert(fd >= 0 && cloexec_set(fd));
    uint8_t in[48], reply[48], tag[TAG_SIZE], frame[FRAME_SIZE];
    Session s;
    Event e;
    poll_read(fd, in, 32);
    assert(handshake_answer(&s, tag, reply, psk, in) && net_send_now(fd, reply, sizeof reply));
    poll_read(fd, in, TAG_SIZE);
    assert(crypto_verify16(in, tag) == 0);
    poll_read(fd, in, RECORD_SIZE);
    assert(!read_blocks(fd));  /* nonblocking; the client now waits for our reply */
    assert(open_record(&s, frame, in) && decode(&e, frame) && e.kind == KEY_DOWN && e.code == 9);
    encode(frame, (Event){PING, 0, 0, 0});
    assert(seal(&s, in, frame) && net_send_now(fd, in, RECORD_SIZE));
    assert(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
    CloseHandle(thread);
    net_close(fd);

    /* The blocking accept with its handshake: a wrong key fails, the right one by name works. */
    u_long blocking = 0;
    assert(ioctlsocket((SOCKET)listener, FIONBIO, &blocking) == 0);
    for (int right = 0; right <= 1; ++right) {
        Dial named = {port, psk, right};
        thread = CreateThread(NULL, 0, dial_named, &named, 0, NULL);
        assert(thread);
        fd = net_accept(listener, psk, &s);
        assert(right ? fd >= 0 && cloexec_set(fd) : fd < 0);
        if (fd >= 0)
            net_close(fd);
        assert(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
        CloseHandle(thread);
    }

    /* A closed port is refused at once, not after the connect timeout, and leaves no socket
     * behind: a client retries in a loop for as long as the server is down. */
    net_close(listener);
    DWORD handles, handles_after;
    assert(GetProcessHandleCount(GetCurrentProcess(), &handles));
    DWORD before = GetTickCount();
    assert(net_connect("127.0.0.1", port, psk, &s) < 0);
    DWORD elapsed = GetTickCount() - before;
    assert(GetProcessHandleCount(GetCurrentProcess(), &handles_after));
    /* Without SYN retries Windows refuses at once too; Windows 7 and older still take about 2 s. */
    assert(elapsed < 1000);
    assert(handles_after == handles);
    crypto_wipe(psk, KEY_SIZE);
}

/* A peer that has gone away (here: reset) fails the send. */
static void socket_closed_peer(void)
{
    int sv[2];
    tcp_pair(sv);
    struct linger reset = {1, 0};
    assert(setsockopt((SOCKET)sv[1], SOL_SOCKET, SO_LINGER, (const char *)&reset, sizeof reset) == 0);
    net_close(sv[1]);
    uint8_t record[RECORD_SIZE] = {0};
    assert(!send_all(sv[0], record, sizeof record));
    net_close(sv[0]);
}

/* chmod 0644 stand-in: let Everyone read the file too. */
static void share_with_everyone(const char *path)
{
    BYTE everyone[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof everyone;
    assert(CreateWellKnownSid(WinWorldSid, NULL, everyone, &size));
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    assert(GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &sd)
           == ERROR_SUCCESS);
    EXPLICIT_ACCESS_A access;
    memset(&access, 0, sizeof access);
    access.grfAccessPermissions = GENERIC_READ;
    access.grfAccessMode = GRANT_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    access.Trustee.ptstrName = (LPSTR)everyone;
    assert(SetEntriesInAclA(1, &access, old, &acl) == ERROR_SUCCESS);
    assert(SetNamedSecurityInfoA((LPSTR)path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL)
           == ERROR_SUCCESS);
    LocalFree(acl);
    LocalFree(sd);
}

typedef BOOLEAN (WINAPI *MakeLink)(LPCSTR, LPCSTR, DWORD);

static void keyfile(void)
{
    char dir[MAX_PATH], path[MAX_PATH + 16], short_path[MAX_PATH + 32];
    char real[MAX_PATH + 32], link[MAX_PATH + 32], fifo[64];
    DWORD length = GetTempPathA(MAX_PATH, dir);
    assert(length && length < MAX_PATH);
    snprintf(path, sizeof path, "%ssaakvm-key-%lu", dir, (unsigned long)GetCurrentProcessId());
    snprintf(short_path, sizeof short_path, "%s.short", path);
    snprintf(real, sizeof real, "%s.real", path);
    snprintf(link, sizeof link, "%s.link", path);
    uint8_t psk[KEY_SIZE];
    assert(key_generate(path) == 1);
    assert(key_generate(path) == 0);
    assert(key_load(psk, path) == 1);
    uint8_t written[KEY_SIZE + 1];  /* the key is the file's 32 bytes, read back whole */
    FILE *file = fopen(path, "rb");
    assert(file && fread(written, 1, sizeof written, file) == KEY_SIZE && !memcmp(written, psk, KEY_SIZE));
    fclose(file);

    share_with_everyone(path);
    assert(key_load(psk, path) == 0);

    assert(key_generate(real) == 1);
    /* Creating a link takes Developer Mode or an elevated account; Vista and later only. */
    MakeLink make_link = (MakeLink)(void (*)(void))GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                                    "CreateSymbolicLinkA");
    if (make_link && (make_link(link, real, 2 /* ALLOW_UNPRIVILEGED_CREATE */) || make_link(link, real, 0)))
        assert(key_load(psk, link) == 0);
    else
        puts("skipped: key file behind a symbolic link; this account cannot create one");

    /* The FIFO stand-in: a named pipe is refused, not waited on. */
    snprintf(fifo, sizeof fifo, "\\\\.\\pipe\\saakvm-key-%lu", (unsigned long)GetCurrentProcessId());
    HANDLE pipe = CreateNamedPipeA(fifo, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 64, 64, 0, NULL);
    assert(pipe != INVALID_HANDLE_VALUE);
    assert(key_load(psk, fifo) == 0);
    CloseHandle(pipe);
    /* CR LF and Ctrl-Z would be mangled by a text-mode read. */
    uint8_t binary[KEY_SIZE] = {'\r', '\n', 0x1A, '\n'};
    assert(key_generate(short_path) == 1);  /* private like a key; its bytes are replaced below */
    file = fopen(short_path, "wb");
    assert(file && fwrite(binary, 1, KEY_SIZE, file) == KEY_SIZE && fclose(file) == 0);
    assert(key_load(psk, short_path) == 1 && memcmp(psk, binary, KEY_SIZE) == 0);
    file = fopen(short_path, "wb");
    assert(file && fwrite(psk, 1, 31, file) == 31 && fclose(file) == 0);
    assert(key_load(psk, short_path) == 0);
    assert(key_load(psk, dir) == 0);
    crypto_wipe(psk, KEY_SIZE);
    remove(path);
    remove(short_path);
    remove(link);
    remove(real);
}
#else
static void socket_roundtrip(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sv[0]);
        Session s;
        assert(handshake(sv[1], psk, &s, 1));
        uint8_t in[RECORD_SIZE];
        assert(read_all(sv[1], in, RECORD_SIZE));
        uint8_t frame[FRAME_SIZE];
        assert(open_record(&s, frame, in));
        Event e;
        assert(decode(&e, frame) && e.kind == KEY_DOWN && e.code == 7);
        close(sv[1]);
        _exit(0);
    }
    close(sv[1]);
    Session s;
    assert(handshake(sv[0], psk, &s, 0));
    uint8_t frame[FRAME_SIZE];
    encode(frame, (Event){KEY_DOWN, 7, 0, 0});
    uint8_t record[RECORD_SIZE];
    assert(seal(&s, record, frame));
    assert(send_all(sv[0], record, RECORD_SIZE));
    close(sv[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    crypto_wipe(psk, KEY_SIZE);
}

static void socket_wrong_psk(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sv[0]);
        uint8_t psk[KEY_SIZE];
        assert(random_bytes(psk, KEY_SIZE));
        Session s;
        assert(!handshake(sv[1], psk, &s, 1));
        crypto_wipe(psk, KEY_SIZE);
        close(sv[1]);
        _exit(0);
    }
    close(sv[1]);
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Session s;
    assert(!handshake(sv[0], psk, &s, 0));
    crypto_wipe(psk, KEY_SIZE);
    close(sv[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void socket_stall(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sv[0]);
        uint8_t partial[31] = {0};
        assert(write(sv[1], partial, sizeof partial) == (ssize_t)sizeof partial);
        sleep(10);
        close(sv[1]);
        _exit(0);
    }
    close(sv[1]);
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    Session s;
    struct timeval before, after;
    gettimeofday(&before, NULL);
    assert(!handshake(sv[0], psk, &s, 1));
    gettimeofday(&after, NULL);
    long elapsed = (after.tv_sec - before.tv_sec) * 1000
        + (after.tv_usec - before.tv_usec) / 1000;
    assert(elapsed >= 1800 && elapsed < 5000);  /* gives up at the 2 s deadline, not later */
    crypto_wipe(psk, KEY_SIZE);
    close(sv[0]);
    kill(pid, SIGKILL);
    int status;
    waitpid(pid, &status, 0);
}

/* A peer that dies mid-handshake fails it at once, not at the 2-second deadline. */
static void socket_peer_dies(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    for (int server = 0; server <= 1; ++server) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        uint8_t partial[20] = {0};
        assert(write(sv[1], partial, sizeof partial) == (ssize_t)sizeof partial);
        close(sv[1]);
        Session s;
        struct timeval before, after;
        gettimeofday(&before, NULL);
        assert(!handshake(sv[0], psk, &s, server));
        gettimeofday(&after, NULL);
        long elapsed = (after.tv_sec - before.tv_sec) * 1000
            + (after.tv_usec - before.tv_usec) / 1000;
        assert(elapsed < 1000);
        close(sv[0]);
    }
    crypto_wipe(psk, KEY_SIZE);
}

/* A reader that stops draining: sends fail instead of blocking, then data and EOF still arrive. */
static void socket_backpressure(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(net_nonblocking(sv[0]) && net_nonblocking(sv[1]));
    uint8_t record[RECORD_SIZE] = {0}, in[RECORD_SIZE];
    assert(net_recv(sv[1], in, sizeof in) == 0);
    long sent = 0;
    while (net_send_now(sv[0], record, sizeof record))
        assert(++sent < 1000000);
    assert(sent > 0);
    assert(net_send_some(sv[0], record, sizeof record) == 0);
    assert(net_recv(sv[1], in, sizeof in) == RECORD_SIZE);
    close(sv[0]);
    while (net_recv(sv[1], in, sizeof in) > 0)
        ;
    assert(net_recv(sv[1], in, sizeof in) == -1);
    close(sv[1]);
}

/* Writes buf in three pieces 150 ms apart, as a slow link may deliver it: well inside the
 * 2-second handshake deadline, but only if the deadline clock runs at the right rate. */
static void write_pieces(int fd, const uint8_t *buf, size_t size)
{
    size_t cut[] = {0, size / 3, size / 2, size};
    for (int i = 0; i < 3; ++i) {
        assert(write(fd, buf + cut[i], cut[i + 1] - cut[i]) == (ssize_t)(cut[i + 1] - cut[i]));
        sleep_us(150000);
    }
}

/* The handshake waits for the rest of a message that arrives in pieces, in both roles. */
static void socket_pieces(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    for (int server = 0; server <= 1; ++server) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            close(sv[0]);
            Ephemeral e;
            Session s;
            uint8_t in[48], own[TAG_SIZE], peer[TAG_SIZE], out[48];
            assert(ephemeral_make(&e));
            if (server) {  /* the peer is a client */
                write_pieces(sv[1], e.pub, 32);
                assert(read_all(sv[1], in, 48));
                assert(session_derive(&s, own, peer, psk, &e, in, 0));
                assert(crypto_verify16(in + 32, peer) == 0);
                write_pieces(sv[1], own, TAG_SIZE);
            } else {
                assert(read_all(sv[1], in, 32));
                assert(session_derive(&s, own, peer, psk, &e, in, 1));
                memcpy(out, e.pub, 32);
                memcpy(out + 32, own, TAG_SIZE);
                write_pieces(sv[1], out, 48);
                assert(read_all(sv[1], in, TAG_SIZE) && crypto_verify16(in, peer) == 0);
            }
            _exit(0);
        }
        close(sv[1]);
        Session s;
        assert(handshake(sv[0], psk, &s, server));
        close(sv[0]);
        int status;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    crypto_wipe(psk, KEY_SIZE);
}

static int cloexec_set(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && (flags & FD_CLOEXEC);
}

/* Can this host listen on IPv6 and take IPv4 on the same socket? OpenBSD cannot, nor a
 * host with IPv6 turned off. */
static int dual_stack(void)
{
    struct sockaddr_in6 any;
    memset(&any, 0, sizeof any);
    any.sin6_family = AF_INET6;
    any.sin6_addr = in6addr_any;
    int fd = socket(AF_INET6, SOCK_STREAM, 0), zero = 0;
    int ok = fd >= 0 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero) == 0
        && bind(fd, (struct sockaddr *)&any, sizeof any) == 0;
    if (fd >= 0)
        close(fd);
    return ok;
}

/* Reads one whole message the way the server does: poll, then nonblocking reads. */
static void poll_read(int fd, uint8_t *buf, size_t size)
{
    size_t used = 0;
    for (int i = 0; used < size; ++i) {
        int fds[1] = {fd};
        uint8_t ready[1];
        assert(i < 500 && net_poll(fds, 1, ready));
        long n = ready[0] ? net_recv(fd, buf + used, size - used) : 0;
        assert(n >= 0);
        used += (size_t)n;
        if (!n)
            sleep_us(10000);
    }
}

/* The TCP path as the server and client run it: listen on every address, connect, the
 * nonblocking server-side handshake (accept, poll, answer), then a record each way. */
static void socket_tcp(void)
{
    uint8_t psk[KEY_SIZE];
    assert(random_bytes(psk, KEY_SIZE));
    int listener = net_listen("0");
    assert(listener >= 0 && cloexec_set(listener) && net_nonblocking(listener));
    struct sockaddr_storage address;
    socklen_t size = sizeof address;
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    int reuse = 0;
    socklen_t reuse_size = sizeof reuse;  /* a restarted server must not wait out TIME_WAIT */
    assert(getsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, &reuse_size) == 0 && reuse);
    /* Every address, so other computers reach it; both families where the host can. */
    if (address.ss_family == AF_INET6) {
        struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&address;
        assert(!memcmp(&a6->sin6_addr, &in6addr_any, sizeof in6addr_any));
    } else {
        assert(!dual_stack());
        assert(((struct sockaddr_in *)&address)->sin_addr.s_addr == htonl(INADDR_ANY));
    }
    char port[8];  /* both families keep the port at the same offset */
    snprintf(port, sizeof port, "%u", (unsigned)ntohs(((struct sockaddr_in *)&address)->sin_port));
    assert(net_listen(port) < 0);  /* in use stays in use */

    int lfds[1] = {listener};
    uint8_t ready[1] = {1};
    assert(net_poll(lfds, 1, ready) && !ready[0]);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        Session s;
        int fd = net_connect("127.0.0.1", port, psk, &s);
        assert(fd >= 0 && cloexec_set(fd) && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
        uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
        encode(frame, (Event){KEY_DOWN, 9, 0, 0});
        assert(seal(&s, record, frame) && send_all(fd, record, RECORD_SIZE));
        assert(read_all(fd, record, RECORD_SIZE) && open_record(&s, frame, record));
        Event e;
        assert(decode(&e, frame) && e.kind == PING);
        net_close(fd);
        _exit(0);
    }
    for (int i = 0; i < 500 && !ready[0]; ++i) {
        sleep_us(10000);
        assert(net_poll(lfds, 1, ready));
    }
    assert(ready[0]);
    int fd = net_accept_socket(listener);
    assert(fd >= 0 && cloexec_set(fd) && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    uint8_t in[48], reply[48], tag[TAG_SIZE], frame[FRAME_SIZE];
    Session s;
    Event e;
    poll_read(fd, in, 32);
    assert(handshake_answer(&s, tag, reply, psk, in) && net_send_now(fd, reply, sizeof reply));
    poll_read(fd, in, TAG_SIZE);
    assert(crypto_verify16(in, tag) == 0);
    poll_read(fd, in, RECORD_SIZE);
    assert(open_record(&s, frame, in) && decode(&e, frame) && e.kind == KEY_DOWN && e.code == 9);
    encode(frame, (Event){PING, 0, 0, 0});
    assert(seal(&s, in, frame) && net_send_now(fd, in, RECORD_SIZE));
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    net_close(fd);

    /* The blocking accept with its handshake: a wrong key fails, the right one by name works. */
    assert(fcntl(listener, F_SETFL, fcntl(listener, F_GETFL) & ~O_NONBLOCK) == 0);
    for (int right = 0; right <= 1; ++right) {
        pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            uint8_t key[KEY_SIZE];
            memcpy(key, psk, KEY_SIZE);
            key[0] ^= (uint8_t)!right;
            Session c;
            int c_fd = net_connect("localhost", port, key, &c);
            assert(right ? c_fd >= 0 : c_fd < 0);
            if (c_fd >= 0)
                net_close(c_fd);
            _exit(0);
        }
        fd = net_accept(listener, psk, &s);
        assert(right ? fd >= 0 && cloexec_set(fd) : fd < 0);
        if (fd >= 0)
            net_close(fd);
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    /* A closed port is refused at once, not after the connect timeout, and leaves no socket
     * behind: a client retries in a loop for as long as the server is down. */
    net_close(listener);
    struct timeval before, after;
    int lowest = dup(0);
    close(lowest);
    gettimeofday(&before, NULL);
    assert(net_connect("127.0.0.1", port, psk, &s) < 0);
    gettimeofday(&after, NULL);
    assert((after.tv_sec - before.tv_sec) * 1000 + (after.tv_usec - before.tv_usec) / 1000 < 1000);
    int next = dup(0);
    close(next);
    assert(next == lowest);
    crypto_wipe(psk, KEY_SIZE);
}

/* A peer that has gone away fails the send instead of killing us (SIGPIPE is ignored). */
static void socket_closed_peer(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[1]);
    uint8_t record[RECORD_SIZE] = {0};
    assert(!send_all(sv[0], record, sizeof record));
    close(sv[0]);
}

static void keyfile(void)
{
    char dir[] = "/tmp/saakvm-net-XXXXXX";
    char *tmp = mkdtemp(dir);
    assert(tmp != NULL);

    char path[256], real[256], link[256], short_path[256];
    snprintf(path, sizeof path, "%s/key", tmp);
    snprintf(real, sizeof real, "%s/real", tmp);
    snprintf(link, sizeof link, "%s/link", tmp);
    snprintf(short_path, sizeof short_path, "%s/short", tmp);

    uint8_t psk[KEY_SIZE];

    assert(key_generate(path) == 1);
    struct stat st;
    assert(stat(path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);
    assert(key_generate(path) == 0);
    assert(key_load(psk, path) == 1);
    uint8_t written[KEY_SIZE + 1];  /* the key is the file's 32 bytes, read back whole */
    int kfd = open(path, O_RDONLY);
    assert(kfd >= 0 && read(kfd, written, sizeof written) == KEY_SIZE && !memcmp(written, psk, KEY_SIZE));
    close(kfd);

    assert(chmod(path, 0644) == 0);
    assert(key_load(psk, path) == 0);

    assert(key_generate(real) == 1);
    assert(symlink(real, link) == 0);
    assert(key_load(psk, link) == 0);

    int fd = open(short_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    uint8_t thirtyone[31] = {0};
    assert(write(fd, thirtyone, sizeof thirtyone) == (ssize_t)sizeof thirtyone);
    close(fd);
    assert(chmod(short_path, 0600) == 0);
    assert(key_load(psk, short_path) == 0);

    char fifo[256];
    snprintf(fifo, sizeof fifo, "%s/fifo", tmp);
    assert(mkfifo(fifo, 0600) == 0);
    assert(key_load(psk, fifo) == 0);

    /* Not readable by us, though ours: refused at open (root reads anything, so skip there). */
    if (geteuid() != 0) {
        assert(chmod(path, 0200) == 0);
        assert(key_load(psk, path) == 0);
    }

    crypto_wipe(psk, KEY_SIZE);
    unlink(path);
    unlink(real);
    unlink(link);
    unlink(short_path);
    unlink(fifo);
    rmdir(tmp);
}

/* More descriptors than the server could ever hold: refused, not overrun. */
static void poll_bound(void)
{
    static int fds[1101];
    static uint8_t readable[1101];
    assert(!net_poll(fds, 1101, readable));
}

/* An IPv4 loopback listener on a free port, backlog as given. */
static int loopback_listener(int backlog, struct sockaddr_in *address, char port[8])
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(address, 0, sizeof *address);
    address->sin_family = AF_INET;
    /* 127.0.0.1: FreeBSD hides INADDR_LOOPBACK under _POSIX_C_SOURCE. */
    address->sin_addr.s_addr = htonl(0x7f000001);
    socklen_t size = sizeof *address;
    assert(listener >= 0 && bind(listener, (struct sockaddr *)address, size) == 0 && listen(listener, backlog) == 0);
    assert(getsockname(listener, (struct sockaddr *)address, &size) == 0);
    snprintf(port, 8, "%u", (unsigned)ntohs(address->sin_port));
    return listener;
}

static long since_ms(const struct timeval *before)
{
    struct timeval after;
    gettimeofday(&after, NULL);
    return (after.tv_sec - before->tv_sec) * 1000 + (after.tv_usec - before->tv_usec) / 1000;
}

/* A server that hangs up before it answers fails the connect at once. */
static void socket_hangup(void)
{
    struct sockaddr_in address;
    char port[8];
    int listener = loopback_listener(1, &address, port);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(accept(listener, NULL, NULL));
        _exit(0);
    }
    uint8_t psk[KEY_SIZE] = {0};
    Session s;
    struct timeval before;
    gettimeofday(&before, NULL);
    assert(net_connect("127.0.0.1", port, psk, &s) < 0);
    assert(since_ms(&before) < 1000);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(listener);
}

#ifdef __linux__
/* A server that never answers (here: its backlog is full, so Linux drops the SYN) is given
 * up at the connect deadline, not after the kernel's minutes of retries. */
static void socket_unanswered(void)
{
    struct sockaddr_in address;
    char port[8];
    int listener = loopback_listener(0, &address, port), queued[4];
    for (int i = 0; i < 4; ++i) {  /* fill the backlog; later ones wait for a SYN-ACK */
        queued[i] = socket(AF_INET, SOCK_STREAM, 0);
        assert(queued[i] >= 0 && fcntl(queued[i], F_SETFL, O_NONBLOCK) == 0);
        assert(connect(queued[i], (struct sockaddr *)&address, sizeof address) == 0 || errno == EINPROGRESS);
    }
    uint8_t psk[KEY_SIZE] = {0};
    Session s;
    struct timeval before;
    gettimeofday(&before, NULL);
    assert(net_connect("127.0.0.1", port, psk, &s) < 0);
    long elapsed = since_ms(&before);
    assert(elapsed >= 2900 && elapsed < 4500);  /* CONNECT_MS is 3000 */
    for (int i = 0; i < 4; ++i)
        close(queued[i]);
    close(listener);
}
#endif
#endif

static long clock_ms(void)
{
#ifdef _WIN32
    return (long)GetTickCount();
#else
    struct timeval t;
    gettimeofday(&t, NULL);
    return t.tv_sec * 1000L + t.tv_usec / 1000;
#endif
}

/* A connected pair: sv[0] runs the handshake, sv[1] is the scripted peer. */
static void stream_pair(int sv[2])
{
#ifdef _WIN32
    tcp_pair(sv);
#else
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
#endif
}

/* Replies a peer may give mid-handshake: each fails at once and leaves no session behind. */
static void handshake_refusals(void)
{
    uint8_t psk[KEY_SIZE], zero[48] = {0}, foreign[48] = {0};
    assert(random_bytes(psk, KEY_SIZE));
    Ephemeral e;
    assert(ephemeral_make(&e));
    memcpy(foreign, e.pub, 32);  /* a real key, then a tag made without the psk */
    const struct {
        int server;
        const uint8_t *reply;
        size_t size;
    } cases[] = {
        {0, zero, 0},      /* the server's side ends before it answers */
        {0, zero, 48},     /* a low-order key: no shared secret */
        {1, zero, 32},
        {1, foreign, 48},
    };
    Session s, wiped;
    memset(&wiped, 0, sizeof wiped);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        int sv[2];
        stream_pair(sv);
        assert(!cases[i].size || send_all(sv[1], cases[i].reply, cases[i].size));
#ifdef _WIN32
        assert(shutdown((SOCKET)sv[1], SD_SEND) == 0);
#else
        assert(shutdown(sv[1], SHUT_WR) == 0);
#endif
        long before = clock_ms();
        assert(!handshake(sv[0], psk, &s, cases[i].server));
        assert(clock_ms() - before < 1000 && !memcmp(&s, &wiped, sizeof s));
        net_close(sv[0]);
        net_close(sv[1]);
    }
    crypto_wipe(&e, sizeof e);
    crypto_wipe(psk, KEY_SIZE);
}

/* Names that do not resolve fail before a socket is made; an empty backlog does not block. */
static void socket_refusals(void)
{
    uint8_t psk[KEY_SIZE] = {0};
    Session s;
    assert(net_listen("no-such-service") < 0);
    assert(net_connect("127.0.0.1", "no-such-service", psk, &s) < 0);
    long before = clock_ms();
    assert(net_connect("255.255.255.255", "9", psk, &s) < 0);  /* broadcast: no TCP peer */
    assert(clock_ms() - before < 1000);
    int listener = net_listen("0");
    assert(listener >= 0 && net_nonblocking(listener));
    assert(net_accept(listener, psk, &s) < 0);
    net_close(listener);
}

int main(void)
{
#ifdef _WIN32
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    core_derive();
    core_wrong_psk();
    core_reflection();
    core_role_swap();
    core_zero_peer();
    core_records();
    core_spec();
    socket_roundtrip();
    socket_wrong_psk();
    socket_stall();
    socket_peer_dies();
    socket_backpressure();
    socket_pieces();
    socket_tcp();
    socket_closed_peer();
    keyfile();
    handshake_refusals();
    socket_refusals();
#ifndef _WIN32
    poll_bound();
    socket_hangup();
#ifdef __linux__
    socket_unanswered();
#endif
#endif
    puts("net transport tests passed");
    return 0;
}
