/* Literal frames, including CRC, independent of the production encoder.
 * Time moves only when a test advances it. No hardware or RTOS headers. */
#include "drivers/modbus_rtu.h"
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static struct
{
    uint64_t now, done;
    uint8_t sent[8];
    uart_bus_sample_t events[80];
    unsigned starts, aborts, reads, head, tail;
    bool reject, lose;
    uart_bus_tx_t tx;
} sim;

static modbus_rtu_t master;
static const modbus_rtu_request_t holding = {1, 3, 0, 2};
static const modbus_rtu_point_t float_point = {0, RTU_F32, 2, 0, 0, 1, 0};
static const uint8_t good[] = {1,3,4,0x3f,0x80,0,0,0xf7,0xcf};

static uint64_t now_us(void *ctx)
{
    assert(ctx == &sim);
    return sim.now;
}

static bool start(void *ctx, const uint8_t *data, size_t length)
{
    assert(ctx == &sim && length == sizeof(sim.sent));
    if (sim.reject)
        return false;
    ++sim.starts;
    memcpy(sim.sent, data, length);
    sim.done = sim.now + 5000;
    sim.tx = UART_BUS_TX_COMPLETE;
    return true;
}

static uart_bus_tx_t status(void *ctx, uint64_t *finished)
{
    assert(ctx == &sim);
    *finished = sim.done;
    return sim.now < sim.done ? UART_BUS_TX_ACTIVE : sim.tx;
}

static void abort_tx(void *ctx)
{
    assert(ctx == &sim);
    ++sim.aborts;
}

static uart_bus_rx_t receive(void *ctx, uart_bus_sample_t *sample)
{
    assert(ctx == &sim);
    ++sim.reads;
    if (sim.lose)
    {
        sim.lose = false;
        return UART_BUS_RX_LOST;
    }
    if (sim.head == sim.tail || sim.events[sim.tail].completed_us > sim.now)
        return UART_BUS_RX_EMPTY;
    *sample = sim.events[sim.tail++];
    return UART_BUS_RX_BYTE;
}

static const uart_bus_vtbl_t ops = {
    .now_us = now_us, .start = start, .status = status, .abort_tx = abort_tx, .receive = receive
};
static const uart_bus_t bus = {&ops, &sim};

static void reset(void)
{
    memset(&sim, 0, sizeof(sim));
    sim.now = UINT32_MAX - 1000u;
    assert(modbus_rtu_init(&master, &bus, 19200));
    assert(modbus_rtu_poll(&master) == RTU_IDLE);
}

static void queue(const uint8_t *data, unsigned length, uint64_t first)
{
    for (unsigned i = 0; i < length; ++i)
    {
        assert(sim.head < 80);
        sim.events[sim.head++] = (uart_bus_sample_t){first + 573u * i, data[i]};
    }
}

static void send_request(modbus_rtu_request_t request)
{
    assert(modbus_rtu_begin(&master, &request) == RTU_PENDING);
    request.slave = 0; /* caller storage may be reused */
    sim.now += 2005;
    assert(modbus_rtu_poll(&master) == RTU_PENDING && !sim.starts);
    ++sim.now;
    assert(modbus_rtu_poll(&master) == RTU_PENDING && sim.starts == 1);
    assert(modbus_rtu_begin(&master, &holding) == RTU_BUSY);
    assert(modbus_rtu_poll(&master) == RTU_PENDING);
    sim.now = sim.done;
}

static void expect_no_value(void)
{
    double value = 42;
    assert(modbus_rtu_decode(&master, &float_point, &value) != RTU_OK && value == 42);
}

static void reply(const uint8_t *bytes, unsigned n, modbus_rtu_result_t expected)
{
    queue(bytes, n, sim.done + 2579);
    sim.now = sim.events[sim.head - 1].completed_us + 2006;
    assert(modbus_rtu_poll(&master) == expected);
    assert(modbus_rtu_poll(&master) == expected);
    if (expected != RTU_OK)
        expect_no_value();
}

static void test_contract(void)
{
    uart_bus_vtbl_t incomplete = ops;
    incomplete.receive = NULL;
    const uart_bus_t missing = {&incomplete, &sim};
    assert(!modbus_rtu_init(NULL, &bus, 19200));
    assert(!modbus_rtu_init(&master, &missing, 19200));
    assert(!modbus_rtu_init(&master, &bus, 0));
    assert(!modbus_rtu_init(&master, &bus, 14400));
    assert(modbus_rtu_poll(NULL) == RTU_INVALID);
    assert(modbus_rtu_begin(NULL, &holding) == RTU_INVALID);
    const unsigned rates[] = {9600,19200,38400,57600,115200};
    const unsigned gaps[] = {1719,860,750,750,750};
    const unsigned silences[] = {4011,2006,1750,1750,1750};
    const unsigned chars[] = {1146,573,287,191,96};
    for (unsigned i = 0; i < 5; ++i)
    {
        reset();
        assert(modbus_rtu_init(&master, &bus, rates[i]));
        assert(master.gap_us == gaps[i] && master.silence_us == silences[i]);
        assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
        sim.now += silences[i];
        assert(modbus_rtu_poll(&master) == RTU_PENDING && sim.starts == 1);
        sim.done = sim.now + 8u * chars[i];
        for (unsigned j = 0; j < sizeof(good); ++j)
            queue(good+j, 1, sim.done + silences[i] + (j+1u) * chars[i]);
        sim.now = sim.events[8].completed_us + silences[i];
        assert(modbus_rtu_poll(&master) == RTU_OK);
    }
    reset();
    const modbus_rtu_request_t invalid[] = {
        {0,3,0,1},{248,3,0,1},{1,6,0,1},{1,16,0,1},{1,3,65535,2},{1,3,0,0},{1,4,0,17}
    };
    assert(modbus_rtu_begin(&master, NULL) == RTU_INVALID);
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
        assert(modbus_rtu_begin(&master, invalid+i) == RTU_INVALID);
    assert(!sim.starts);
    expect_no_value();
}

static void test_frames(void)
{
    reset();
    send_request(holding);
    const uint8_t request[] = {1,3,0,0,0,2,0xc4,0x0b};
    assert(!memcmp(sim.sent, request, 8));
    queue(good, 9, sim.done + 2579);
    for (unsigned i = 0; i < 9; ++i)
    {
        sim.now = sim.events[i].completed_us;
        assert(modbus_rtu_poll(&master) == RTU_PENDING);
        expect_no_value();
    }
    sim.now += 2005;
    assert(modbus_rtu_poll(&master) == RTU_PENDING);
    ++sim.now;
    assert(modbus_rtu_poll(&master) == RTU_OK);
    double value = -1;
    assert(modbus_rtu_decode(&master, &float_point, &value) == RTU_OK && value == 1);
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    expect_no_value();

    reset();
    send_request((modbus_rtu_request_t){2,4,65535,1});
    const uint8_t input[] = {2,4,0xff,0xff,0,1,0x31,0xdd};
    const uint8_t negative[] = {2,4,2,0xff,0xfe,0x3d,0x40};
    assert(!memcmp(sim.sent, input, 8));
    reply(negative, sizeof(negative), RTU_OK);
    modbus_rtu_point_t scaled = {65535,RTU_I16,1,0,0,0.5,10};
    assert(modbus_rtu_decode(&master, &scaled, &value) == RTU_OK && value == 9);
    scaled.width = 2;
    scaled.type = RTU_I32;
    assert(modbus_rtu_decode(&master, &scaled, &value) == RTU_INVALID && value == 9);

    reset();
    send_request((modbus_rtu_request_t){247,4,65520,16});
    const uint8_t maximum[] = {247,4,0xff,0xf0,0,16,0xd5,0x77};
    assert(!memcmp(sim.sent, maximum, 8));
    uint8_t full[38] = {247,4,32};
    for (unsigned i = 0; i < 32; ++i) full[3+i] = (uint8_t)i;
    full[35] = 0xa7;
    full[36] = 0xa0;
    reply(full, 37, RTU_OK);
    scaled = (modbus_rtu_point_t){65534,RTU_U32,2,0,0,1,0};
    assert(modbus_rtu_decode(&master, &scaled, &value) == RTU_OK && value == 0x1c1d1e1f);
    reset();
    send_request((modbus_rtu_request_t){247,4,65520,16});
    reply(full, 38, RTU_LENGTH);
}

static void test_errors(void)
{
    const uint8_t foreign[] = {2,3,4,0x3f,0x80,0,0,0xc4,0xcf};
    const uint8_t wrong_fc[] = {1,4,4,0x3f,0x80,0,0,0xf6,0x78};
    const uint8_t short_count[] = {1,3,2,0,1,0x79,0x84};
    const uint8_t exception[] = {1,0x83,2,0xc0,0xf1};
    uint8_t corrupt[10] = {0};
    memcpy(corrupt, good, 9);
    reset(); send_request(holding); reply(corrupt, 10, RTU_LENGTH);
    corrupt[4] ^= 1;
    reset(); send_request(holding); reply(corrupt, 9, RTU_CRC);
    reset(); send_request(holding); reply(foreign, 9, RTU_FOREIGN);
    reset(); send_request(holding); reply(wrong_fc, 9, RTU_FOREIGN);
    reset(); send_request(holding); reply(short_count, 7, RTU_LENGTH);
    for (unsigned i = 1; i < sizeof(good); ++i)
    {
        reset(); send_request(holding); reply(good, i, RTU_LENGTH);
    }
    reset(); send_request(holding); reply(exception, 5, RTU_EXCEPTION);
    assert(master.exception_code == 2);
    sim.now += 30000;
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    assert(!master.exception_code && modbus_rtu_poll(&master) == RTU_PENDING);
    reply(good, 9, RTU_OK);
    reset(); send_request(holding); reply(exception, 4, RTU_LENGTH);
    uint8_t bad_exception[] = {1,0x83,3,0xc0,0xf1};
    reset(); send_request(holding); reply(bad_exception, 5, RTU_CRC);
    assert(!master.exception_code);
    reset(); send_request(holding);
    sim.lose = true;
    assert(modbus_rtu_poll(&master) == RTU_TRANSPORT_ERROR);
    reset(); send_request(holding);
    sim.tx = UART_BUS_TX_ACTIVE;
    sim.now += 10000;
    assert(modbus_rtu_poll(&master) == RTU_TRANSPORT_ERROR && sim.aborts == 1);
    reset(); send_request(holding);
    sim.tx = UART_BUS_TX_FAILED;
    assert(modbus_rtu_poll(&master) == RTU_TRANSPORT_ERROR);
    reset();
    sim.reject = true;
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    sim.now += 3000;
    assert(modbus_rtu_poll(&master) == RTU_TRANSPORT_ERROR);
}

static void test_timing(void)
{
    /* A delayed task can see an entire second frame after t3.5. */
    reset(); send_request(holding);
    queue(good, 9, sim.done + 2579);
    queue(good, 9, sim.events[8].completed_us + 2579);
    sim.now += 15000;
    assert(modbus_rtu_poll(&master) == RTU_OK);
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    assert(modbus_rtu_poll(&master) == RTU_PENDING && sim.starts == 1 && sim.tail == 18);

    reset();
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    for (unsigned i = 0; i < 64; ++i) queue(good, 1, sim.now + i * 100);
    sim.now += 10000;
    assert(modbus_rtu_poll(&master) == RTU_BUS_BUSY && !sim.starts && sim.reads == 64);
    reset(); send_request(holding);
    queue(good, 9, sim.done + 2578);
    sim.now += 10000;
    assert(modbus_rtu_poll(&master) == RTU_GAP);
    for (unsigned extra = 860; extra <= 861; ++extra)
    {
        reset(); send_request(holding);
        queue(good, 4, sim.done + 2579);
        queue(good+4, 5, sim.events[3].completed_us + 573 + extra);
        sim.now += 11000;
        assert(modbus_rtu_poll(&master) == (extra == 860 ? RTU_OK : RTU_GAP));
    }
    for (unsigned late = 0; late <= 1; ++late)
    {
        reset(); send_request(holding);
        queue(good, 9, sim.done + 125000 - 2006 - 8 * 573 + late);
        sim.now += 130000; /* service latency must not change wire timestamps */
        assert(modbus_rtu_poll(&master) == (late ? RTU_TIMEOUT : RTU_OK));
    }
    reset(); send_request(holding);
    sim.now += 124999;
    assert(modbus_rtu_poll(&master) == RTU_PENDING);
    ++sim.now;
    assert(modbus_rtu_poll(&master) == RTU_TIMEOUT);
    expect_no_value();
    queue(good, 9, sim.now + 25000); /* final stale byte 416 us before release */
    sim.now += 29999;
    assert(modbus_rtu_begin(&master, &holding) == RTU_BUSY);
    ++sim.now;
    assert(modbus_rtu_begin(&master, &holding) == RTU_PENDING);
    assert(modbus_rtu_poll(&master) == RTU_PENDING && sim.starts == 1);
    sim.now += 2006;
    assert(modbus_rtu_poll(&master) == RTU_PENDING && sim.starts == 2);
    assert(sim.tail == 9);
    /* A byte-identical old reply arriving inside this new valid window
     * is indistinguishable from the expected response on serial RTU. */
    reply(good, 9, RTU_OK);
    assert(sim.tail == 18);
}

static void test_conversions(void)
{
    const uint8_t permutations[][9] = {
        {1,3,4,0x12,0x34,0x56,0x78,0x81,0x07},
        {1,3,4,0x34,0x12,0x78,0x56,0xf6,0x38},
        {1,3,4,0x56,0x78,0x12,0x34,0x66,0xd5},
        {1,3,4,0x78,0x56,0x34,0x12,0x94,0x4e}
    };
    double value;
    for (unsigned i = 0; i < 4; ++i)
    {
        reset(); send_request(holding); reply(permutations[i], 9, RTU_OK);
        const modbus_rtu_point_t p = {0,RTU_U32,2,i & 1,i >> 1,1,0};
        assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK && value == 305419896.0);
    }

    /* Four independent order combinations in one response per row. */
    const uint8_t words[][21] = {
        {1,3,16, 0x80,0,0,0, 0,0x80,0,0, 0,0,0x80,0, 0,0,0,0x80, 0x32,0x5b},
        {1,3,16, 127,255,255,255, 255,127,255,255, 255,255,127,255, 255,255,255,127, 0x72,0x2b},
        {1,3,16, 63,192,0,0, 192,63,0,0, 0,0,63,192, 0,0,192,63, 0xac,0xb2},
        {1,3,16, 127,128,0,0, 255,128,0,0, 127,192,0,0, 127,128,0,1, 0xa4,0x6a},
        {1,3,16, 128,0,127,255, 0,128,255,127, 255,255,255,255, 0,0,1,0, 0x56,0x3b}
    };
    const modbus_rtu_request_t group = {1,3,10,8};
    for (unsigned row = 0; row < 5; ++row)
    {
        reset(); send_request(group); reply(words[row], 21, RTU_OK);
        for (unsigned i = 0; i < 4; ++i)
        {
            modbus_rtu_point_t p = {10 + 2*i, RTU_I32, 2, i & 1, i >> 1, 1, 0};
            if (row < 2)
            {
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK);
                assert(value == (row ? 2147483647.0 : -2147483648.0));
            }
            else if (row == 2)
            {
                p.type = RTU_F32;
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK && value == 1.5);
            }
            else if (row == 3)
            {
                p.type = RTU_F32;
                p.byte_order = p.word_order = 0;
                value = 33;
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_NONFINITE && value == 33);
            }
            else
            {
                p.address = 14;
                p.type = RTU_U32;
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK && value == 4294967295.0);
                p = (modbus_rtu_point_t){14, RTU_U16, 1, i & 1, 0, 1, 0};
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK && value == 65535);
                p = (modbus_rtu_point_t){10+i, RTU_I16, 1, i>>1, 0, 1, 0};
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK);
                assert(value == (i & 1 ? 32767 : -32768));
                p.type = RTU_U16;
                assert(modbus_rtu_decode(&master, &p, &value) == RTU_OK);
                assert(value == (i & 1 ? 32767 : 32768));
            }
        }
    }
    modbus_rtu_point_t invalid[] = {
        {9,RTU_U16,1,0,0,1,0}, {17,RTU_U32,2,0,0,1,0}, {10,RTU_U16,2,0,0,1,0},
        {10,RTU_F32,1,0,0,1,0}, {10,5,2,0,0,1,0}, {10,RTU_U16,1,0,1,1,0},
        {10,RTU_U16,1,2,0,1,0}, {10,RTU_U32,2,0,2,1,0}, {10,RTU_U16,1,0,0,0,0},
        {10,RTU_U16,1,0,0,NAN,0}, {10,RTU_U16,1,0,0,1,INFINITY}
    };
    value = -5;
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
        assert(modbus_rtu_decode(&master, invalid+i, &value) == RTU_INVALID && value == -5);
    modbus_rtu_point_t overflow = {10,RTU_U16,1,0,0,DBL_MAX,0};
    assert(modbus_rtu_decode(&master, &overflow, &value) == RTU_NONFINITE && value == -5);
}

int main(void)
{
    test_contract();
    test_frames();
    test_errors();
    test_timing();
    test_conversions();
    printf("Modbus RTU master: PASS (%zu bytes on host)\n", sizeof(master));
    return 0;
}
