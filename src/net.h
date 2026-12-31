#ifndef SAAKVM_NET_H
#define SAAKVM_NET_H

#include <stddef.h>
#include <stdint.h>
#include "wire.h"

/* Winsock's FD_SET compares the set's unsigned SOCKETs with fd; the cast keeps -Wsign-compare quiet. */
#ifdef _WIN32
#define FD_ADD(fd, set) FD_SET((SOCKET)(fd), set)
#else
#define FD_ADD(fd, set) FD_SET(fd, set)
#endif

enum { KEY_SIZE = 32, TAG_SIZE = 16, RECORD_SIZE = FRAME_SIZE + 16 };

typedef struct {
    uint8_t send_key[32], recv_key[32];
    uint64_t send_count, recv_count;
} Session;

typedef struct {
    uint8_t secret[32], pub[32];
} Ephemeral;

int random_bytes(uint8_t *buf, size_t size);
int ephemeral_make(Ephemeral *e);
int session_derive(Session *s, uint8_t tag_own[TAG_SIZE], uint8_t tag_peer[TAG_SIZE],
                   const uint8_t psk[KEY_SIZE], const Ephemeral *own, const uint8_t peer_pub[32], int server);
int seal(Session *s, uint8_t out[RECORD_SIZE], const uint8_t frame[FRAME_SIZE]);
int open_record(Session *s, uint8_t frame[FRAME_SIZE], const uint8_t in[RECORD_SIZE]);
int key_generate(const char *path);
int key_load(uint8_t psk[KEY_SIZE], const char *path);
int handshake(int fd, const uint8_t psk[KEY_SIZE], Session *s, int server);
int net_listen(const char *port);
int net_accept(int listener, const uint8_t psk[KEY_SIZE], Session *s);
/* Nonblocking server side, for many peers on one thread. */
int handshake_answer(Session *s, uint8_t tag_peer[TAG_SIZE], uint8_t reply[48],
                     const uint8_t psk[KEY_SIZE], const uint8_t peer_pub[32]);
int net_nonblocking(int fd);
int net_accept_socket(int listener);                  /* -1 when none */
long net_recv(int fd, uint8_t *buf, size_t size);    /* bytes, 0 = would block, -1 = closed */
int net_send_now(int fd, const uint8_t *buf, size_t size);  /* all or fail, never blocks */
long net_send_some(int fd, const uint8_t *buf, size_t size); /* bytes, 0 = would block, -1 = error */
int net_poll(const int *fds, int count, uint8_t *readable); /* zero timeout */
int net_connect(const char *host, const char *port, const uint8_t psk[KEY_SIZE], Session *s);
int send_all(int fd, const uint8_t *buf, size_t size);  /* fails after 10 s, or on a signal */
void net_close(int fd);  /* sockets need closesocket() on Windows */

#endif
