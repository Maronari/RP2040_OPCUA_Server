/* One line per simulated transport grant. Python owns the two real sockets. */
#include "drivers/modbus_tcp_client.h"
#include <assert.h>
#include <stdio.h>

static mb_client_t clients[MB_PEERS];
static char action;

static mb_event_t start(void *ctx, const mb_endpoint_t *e)
{
    (void)ctx;
    assert(e->unit == 255);
    action = 'C';
    return MB_NONE;
}

static int send_request(void *ctx, const uint8_t *bytes, size_t count)
{
    (void)ctx;
    (void)bytes;
    assert(count == 12);
    action = 'W';
    return (int)count;
}

static void detach(void *ctx)
{
    (void)ctx;
    action = 'X';
}

static void grant(mb_client_t *c, unsigned now, char op)
{
    const mb_io_t io = {start, send_request, detach};
    const modbus_tcp_request_t read = {.address=100, .count=1, .function=3};
    c->endpoint.unit = 255;
    action = '-';
    if (op == 'C')
        mb_client_connected(c, c->generation, now);
    else if (op == 'X' || op == 'L')
        mb_client_fail(c, op == 'L' ? MB_NETWORK_CHANGED : MB_RESET, now);
    else if (op == 'R')
    {
        unsigned n;
        uint8_t bytes[MODBUS_TCP_REPLY_BYTES];
        assert(scanf("%u", &n) == 1 && n <= sizeof(bytes));
        for (unsigned j = 0; j < n; ++j)
            assert(scanf("%2hhx", &bytes[j]) == 1);
        mb_client_receive(c, c->generation, bytes, n, now);
    }
    else
        mb_client_step(c, &io, NULL, c->phase == MB_READY ? &read : NULL, now, now);
    printf("%c %d ", action, c->event);
    if (action == 'W')
        for (unsigned j = 0; j < sizeof(c->codec.tx); ++j)
            printf("%02x", c->codec.tx[j]);
    puts("");
    fflush(stdout);
    c->event = MB_NONE;
}

int main(void)
{
    unsigned i, now;
    char op;
    while (scanf("%u %u %c", &i, &now, &op) == 3)
    {
        assert(i < MB_PEERS);
        grant(&clients[i], now, op);
    }
    return 0;
}
