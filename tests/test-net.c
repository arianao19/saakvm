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
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "monocypher.h"
#include "net.h"

#ifndef _WIN32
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
    assert(GetTickCount() - before >= 1800);
    crypto_wipe(psk, KEY_SIZE);
    closesocket(client);
    net_close(listener);
}

static void keyfile(void)
{
    char dir[MAX_PATH], path[MAX_PATH + 16], short_path[MAX_PATH + 16];
    DWORD length = GetTempPathA(MAX_PATH, dir);
    assert(length && length < MAX_PATH);
    snprintf(path, sizeof path, "%ssaakvm-key-%lu", dir, (unsigned long)GetCurrentProcessId());
    snprintf(short_path, sizeof short_path, "%s.short", path);
    uint8_t psk[KEY_SIZE];
    assert(key_generate(path) == 1);
    assert(key_generate(path) == 0);
    assert(key_load(psk, path) == 1);
    /* CR LF and Ctrl-Z would be mangled by a text-mode read. */
    uint8_t binary[KEY_SIZE] = {'\r', '\n', 0x1A, '\n'};
    FILE *file = fopen(short_path, "wb");
    assert(file && fwrite(binary, 1, KEY_SIZE, file) == KEY_SIZE && fclose(file) == 0);
    assert(key_load(psk, short_path) == 1 && memcmp(psk, binary, KEY_SIZE) == 0);
    file = fopen(short_path, "wb");
    assert(file && fwrite(psk, 1, 31, file) == 31 && fclose(file) == 0);
    assert(key_load(psk, short_path) == 0);
    assert(key_load(psk, dir) == 0);
    crypto_wipe(psk, KEY_SIZE);
    remove(path);
    remove(short_path);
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
    assert(elapsed >= 1800);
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

    crypto_wipe(psk, KEY_SIZE);
    unlink(path);
    unlink(real);
    unlink(link);
    unlink(short_path);
    unlink(fifo);
    rmdir(tmp);
}
#endif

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
    socket_roundtrip();
    socket_wrong_psk();
    socket_stall();
#ifndef _WIN32
    socket_peer_dies();
    socket_backpressure();
#endif
    keyfile();
    puts("net transport tests passed");
    return 0;
}
