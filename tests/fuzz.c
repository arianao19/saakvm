/* Random and mutated input for every path that reads bytes from a peer or a file. Run by
 * `make sanitize` under AddressSanitizer and UndefinedBehaviorSanitizer; any memory error,
 * undefined behaviour or a forged record that opens fails the run. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "net.h"
#include "wire.h"

static uint64_t state = 0x9E3779B97F4A7C15u;

static uint64_t next(void)  /* xorshift64: reproducible from the fixed seed */
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

static void fill(uint8_t *buf, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        buf[i] = (uint8_t)next();
}

static int count(void *context, Event event)
{
    (void)event;
    ++*(long *)context;
    return 1;
}

static int fail(const char *what, long round)
{
    fprintf(stderr, "fuzz: %s in round %ld\n", what, round);
    return 1;
}

int main(int argc, char **argv)
{
    long rounds = argc > 1 ? atol(argv[1]) : 200000, emitted = 0;
    uint8_t psk[KEY_SIZE];
    Held held;
    memset(&held, 0, sizeof held);
    fill(psk, sizeof psk);
    for (long r = 0; r < rounds; ++r) {
        uint8_t frame[FRAME_SIZE], record[RECORD_SIZE], out[FRAME_SIZE], pub[32], tag[TAG_SIZE], reply[48];
        Event event;

        /* Frames: random bytes, or a valid frame with one bit flipped. */
        fill(frame, sizeof frame);
        if (r & 1) {
            encode(frame, (Event){(uint8_t)(next() % 16), (uint16_t)next(), (int32_t)next(), (int32_t)next()});
            frame[next() % FRAME_SIZE] ^= (uint8_t)(1u << next() % 8);
        }
        if (decode(&event, frame) && !apply(&held, event, count, &emitted))
            return fail("apply failed", r);

        /* Records: a sealed one opens once; a flipped bit, a replay or random bytes never do. */
        Session a, b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        fill(a.send_key, sizeof a.send_key);
        memcpy(b.recv_key, a.send_key, sizeof b.recv_key);
        fill(frame, sizeof frame);
        if (!seal(&a, record, frame) || !open_record(&b, out, record) || memcmp(out, frame, FRAME_SIZE))
            return fail("sealed record did not round-trip", r);
        if (open_record(&b, out, record))
            return fail("replayed record opened", r);
        if (!seal(&a, record, frame))
            return fail("seal failed", r);
        record[next() % RECORD_SIZE] ^= (uint8_t)(1u << next() % 8);
        if (open_record(&b, out, record))
            return fail("altered record opened", r);
        fill(record, sizeof record);
        if (open_record(&b, out, record))
            return fail("random record opened", r);

        /* Handshake: any 32 bytes an unauthenticated peer may send, including all zeros. */
        fill(pub, sizeof pub);
        if (r % 97 == 0)
            memset(pub, 0, sizeof pub);
        handshake_answer(&a, tag, reply, psk, pub);

        /* Clipboard text. */
        uint8_t text[64];
        size_t n = (size_t)(next() % sizeof text);
        fill(text, n);
        text_valid(text, n);
    }
    release(&held, count, &emitted);

    /* Config files: lines built from real keys and hostile values. */
    static const char *const keys[] = {"mode", "connect", "listen", "key", "toggle_key", "quit_key",
                                       "name", "screen", "x", ""};
    static const char alphabet[] = "abcdefsvrlntcm0123456789 -=:#.[]_/\t\r\x01\x7f\xc3\xa9\xff";
    FILE *sink = fopen("/dev/null", "w");
    for (long r = 0; r < rounds / 50; ++r) {
        static Config config;
        char text[1024];
        size_t used = 0;
        for (int line = (int)(next() % 12); line > 0 && used < sizeof text - 64; --line) {
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%s",
                                     keys[next() % (sizeof keys / sizeof *keys)], next() % 4 ? " = " : "=");
            for (int k = (int)(next() % 40); k > 0 && used < sizeof text - 2; --k)
                text[used++] = alphabet[next() % (sizeof alphabet - 1)];
            text[used++] = '\n';
        }
        FILE *file = tmpfile();
        if (!file || fwrite(text, 1, used, file) != used)
            return fail("tmpfile", r);
        rewind(file);
        config_default(&config);
        if (config_read(&config, file, "fuzz", sink ? sink : stderr) && !config_check(&config))
            config_write(&config, sink ? sink : stderr);
        fclose(file);
    }
    if (sink)
        fclose(sink);
    printf("fuzz: %ld rounds passed\n", rounds);
    return 0;
}
